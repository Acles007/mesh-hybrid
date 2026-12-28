// Hito 9 (Hito 6 Rust): Tier-0 Indexed (TopologyCache VRAM).
// Porte fiel de refs/mesh-hybrid-rs crates/mh-emu/src/topo_cache.rs:
//  - TopoDeps / ResolveTopoDeps (mapeo (space,reg) -> root params)
//  - TopologyCacheKey + BuildTopoDepsKey (hash determinista + tracked VAs)
//  - Bus global de invalidacion (CopyBufferRegion/Resource/Barriers/descriptores)
//  - TopoCacheStore<V> generico (LRU + invalidacion selectiva, sin GPU)
//  - TopoGpuEntry / TopoCompactor + COMPACT_IB_HLSL (compactor GPU determinista)
#pragma once

#include <d3d12.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "emu.h"
#include "track.h"
#include "../dxil/static_topo.h"

namespace mh::emu {

// Budget por defecto de VRAM para index buffers compactados persistentes (64 MiB).
inline constexpr uint64_t kDefaultTopoCacheBytes = 64ull << 20;
// Minimo contabilizado por entrada (evita entradas de coste cero).
inline constexpr uint64_t kMinTopoEntryBytes = 256ull;
// Slots del buffer READBACK de conteos asincronos del compactor.
inline constexpr uint32_t COMPACT_MAX_COUNT_SLOTS = 4096u;
// Tope del mapa de buffers rastreados para invalidacion (fail-safe al superarlo).
inline constexpr size_t kMaxTrackedBuffers = 16384u;

// ---------------------------------------------------------------------------
// Limites / plan de miss de TopologyCache (paridad Rust v0.10.6, puro)
// ---------------------------------------------------------------------------
// D3D12: maximo de thread groups por dimension de Dispatch.
inline constexpr uint32_t kMaxDispatchDim = 65535u;
inline constexpr uint32_t kMaxComputeGroupsPerDim = 65535u;
// Indices R16: el chunk completo debe caber en 0..=65535 (65536 valores).
inline constexpr uint64_t kR16IndexLimit = 65536ull;
// Capacidad maxima del scratch de indices/vertices (48 MiB, contrato DXIL v0.10.12+).
inline constexpr uint64_t kTopoScratchCapBytes = 48ull << 20;

// v0.10.14: detector adaptativo de thrash / low-hit analysis budget / bypass CL.
inline constexpr uint32_t TOPO_DYNAMIC_MISS_THRESHOLD = 4u;
inline constexpr uint32_t TOPO_DYNAMIC_SAME_MISS_THRESHOLD = 2u;
inline constexpr uint32_t TOPO_DYNAMIC_SKIP_COOLDOWN = 64u;
inline constexpr size_t TOPO_DYNAMIC_MAX_PSOS = 4096u;
inline constexpr uint64_t TOPO_LOW_HIT_ANALYSIS_BUDGET = 64ull;
inline constexpr uint64_t TOPO_LOW_HIT_REPROBE_INTERVAL = 1024ull;
inline constexpr uint32_t TOPO_CL_MISS_BYPASS_THRESHOLD = 4u;

struct TopoDynamicSig {
    uint64_t depsHash = 0;
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t z = 0;
    uint32_t cx = 0;
    uint32_t cy = 0;
    uint32_t cz = 0;
    bool operator==(const TopoDynamicSig& o) const noexcept = default;
};

struct TopoMissPlan {
    uint64_t groups = 0;
    uint64_t maxPrimsTotal = 0;
    uint64_t maxIndices = 0;
    uint64_t numBlocks = 0;
    uint64_t idxBytesAligned = 0;
    uint64_t argsOff = 0;
    uint64_t blocksOff = 0;
    uint64_t blocksBytes = 0;
    uint64_t allocBytes = 0;
    bool operator==(const TopoMissPlan& o) const noexcept = default;
};

// Plan valido para un chunk de miss de TopologyCache; nullopt si algun limite
// D3D12, alineacion, overflow u contrato R16 no se puede garantizar.
std::optional<TopoMissPlan> PlanTopoMiss(uint32_t nx, uint32_t ny, uint32_t nz, uint32_t maxPrims,
                                         uint32_t maxVerts, uint32_t maxGroups, bool indexR16,
                                         bool needCompact) noexcept;

// Ajusta `resolved` (conteo de indices del readback asincrono) a
// [1..max_indices]; devuelve (draw_count, clamped). Un valor 0/fuera de rango
// se ignora y se usa max_indices (paridad Rust sanitize_resolved_index_count).
std::pair<uint32_t, bool> SanitizeResolvedIndexCount(std::optional<uint32_t> resolved,
                                                     uint32_t maxIndices) noexcept;

// Referencia (slot + token de generacion) a un slot de readback del compactor.
struct TopoRbHandle {
    uint32_t slot = 0;
    uint64_t token = 0;
    bool operator==(const TopoRbHandle& o) const noexcept { return slot == o.slot && token == o.token; }
};

// `D3D12_ROOT_PARAMETER_TYPE_*` usados al mapear (space, reg) a root indices.
inline constexpr uint32_t kRpTable = 0u;
inline constexpr uint32_t kRpConsts = 1u;
inline constexpr uint32_t kRpCbv = 2u;
inline constexpr uint32_t kRpSrv = 3u;

// ---------------------------------------------------------------------------
// Entorno (testeable)
// ---------------------------------------------------------------------------
// nullptr => auto (true). "off"/"0"/"false"/"no" (case-insensitive, trim) => false.
bool TopoCacheEnabledFromEnv(const char* val) noexcept;
// static cache por proceso: MESH_HYBRID_TOPO_CACHE=auto|off (default auto).
bool TopoCacheEnabled() noexcept;
// MESH_HYBRID_TOPO_CACHE_MB=<1..2048> (default 64 MiB).
uint64_t TopoCacheBudgetBytes() noexcept;

// ---------------------------------------------------------------------------
// Root parameter dependency mapping
// ---------------------------------------------------------------------------
struct TopoDeps {
    bool eligible = false;
    std::vector<uint32_t> srvRootParams;
    std::vector<uint32_t> cbvRootParams;
    // Root params de 32-bit constants que satisfacen bindings CBV (p.ej. MeshInfo).
    std::vector<uint32_t> constRootParams;
    // Root params de descriptor tables cuando un binding de topologia vive en tabla.
    std::vector<uint32_t> tableRootParams;
    bool hasTableDep = false;
    bool usesGroupId = false;
    std::optional<uint32_t> constPrimCount;
    uint32_t maxVerts = 0;
    uint32_t maxPrims = 0;
    // true si constPrimCount == maxPrims (degenerados garantizados = 0).
    bool noDegenerates = false;

    bool operator==(const TopoDeps& o) const noexcept {
        return eligible == o.eligible && srvRootParams == o.srvRootParams && cbvRootParams == o.cbvRootParams &&
               constRootParams == o.constRootParams && tableRootParams == o.tableRootParams &&
               hasTableDep == o.hasTableDep && usesGroupId == o.usesGroupId &&
               constPrimCount == o.constPrimCount && maxVerts == o.maxVerts && maxPrims == o.maxPrims &&
               noDegenerates == o.noDegenerates;
    }
};

TopoDeps ResolveTopoDeps(const mh::dxil::StaticTopologyInfo& info, const std::vector<RsParamLayout>& rsParams);

// ---------------------------------------------------------------------------
// Cache key hash (TopologyCacheKey definido en track.h para ClState)
// ---------------------------------------------------------------------------
struct TopologyCacheKeyHash {
    size_t operator()(const TopologyCacheKey& k) const noexcept;
};

struct TopoDepsKey {
    uint64_t hash = 0;
    std::vector<uint64_t> trackedVas;
};

// Devuelve nullopt si un binding dependiente de topologia no esta presente o
// si un CBV dependiente vive en heap UPLOAD (mutable por CPU sin tracking).
std::optional<TopoDepsKey> BuildTopoDepsKey(const TopoDeps& deps, const track::BindState& bs,
                                            bool (*isUploadVa)(uint64_t)) noexcept;
// v0.10.14: reutiliza trackedVas (sin allocs en hits de TopologyCache).
std::optional<uint64_t> BuildTopoDepsKeyInto(const TopoDeps& deps, const track::BindState& bs,
                                             bool (*isUploadVa)(uint64_t),
                                             std::vector<uint64_t>& trackedVas) noexcept;

// v0.10.14: pool global de MS DXBC + cache de analisis por ms_hash64.
void RegisterMsDxbcForTopo(uint64_t msHash64, const uint8_t* data, size_t len) noexcept;
bool TopoAnalysisIsCached(uint64_t msHash64) noexcept;
void AnalyzeMsTopoForHash(uint64_t msHash64, std::optional<mh::dxil::StaticTopologyInfo>& outInfo,
                          bool& outPerformed) noexcept;
uint64_t DebugTopoAnalysisCalls() noexcept;
void ResetTopoAnalysisStatsForTest() noexcept;
size_t DebugTopoMsPoolLen() noexcept;

// ---------------------------------------------------------------------------
// Bus global de invalidacion (lo alimenta proxy.cpp)
// ---------------------------------------------------------------------------
void RegisterTrackedBuffer(uintptr_t resPtr, uint64_t gpuVa, uint64_t sizeBytes, bool isUploadHeap) noexcept;
void UnregisterTrackedBuffer(uintptr_t resPtr) noexcept;
bool IsUploadHeapVa(uint64_t va) noexcept;
// resPtr==0 invalida todo. Recurso rastreado => range pendiente + tableBufGen.
void NotifyResourceMutated(uintptr_t resPtr) noexcept;
void NotifyDescriptorMutated() noexcept;
void NotifyPsoReleased(uint64_t psoKey) noexcept;

// v0.10.13/14: contadores de entradas activas y diagnostico del bus.
uint64_t DebugTopoActiveEntries() noexcept;
uint64_t DebugTopoActiveDirectEntries() noexcept;
uint64_t DebugTopoInvQueuePushes() noexcept;
uint64_t DebugTopoDynamicSkips() noexcept;
uint64_t DebugTopoClBypassSkips() noexcept;
void ResetTopoDynamicStatsForTest() noexcept;
void NoteTopoDynamicSkip() noexcept;
void NoteTopoClBypassSkip() noexcept;
void TopoActiveEntryAdd(bool direct) noexcept;
void TopoActiveEntrySub(bool direct) noexcept;

struct InvSnapshot {
    uint64_t allGen = 0;
    uint64_t descGen = 0;
    uint64_t tableBufGen = 0;
};
InvSnapshot CurrentInvSnapshot() noexcept;

namespace topo_detail {
uint64_t LoadGlobalAllGen() noexcept;
uint64_t LoadGlobalDescGen() noexcept;
uint64_t LoadGlobalTableBufGen() noexcept;
uint64_t LoadGlobalPendingSeq() noexcept;
void DrainPendingInvalidations(std::vector<std::pair<uint64_t, uint64_t>>* ranges, std::vector<uint64_t>* psos) noexcept;
}  // namespace topo_detail

// ---------------------------------------------------------------------------
// TopoCacheStore<V> generico (retiro diferido por fence por entrada, sin GPU)
// ---------------------------------------------------------------------------
// Paridad con Rust topo_cache.rs v0.10.8+:
//  - entry_id monotono por instancia (0 nunca asignado), nunca reutilizado.
//  - Por entrada: last_used_fence y pending_uses. Las operaciones de uso/retiro
//    se indexan por entry_id, nunca por key (dos instancias con la misma key
//    coexisten: retirada + reinsertada activa/retenida).
//  - pending_release almacena {id, value, last_used_fence, fence, pending_uses,
//    byte_size} (sin key) y contabiliza bytes pendientes en total_bytes()
//    (presupuesto activo + pendiente).
//  - Eviccion/invalidaciones retiran a pending release sin destruir hasta que
//    drain_released(completed) observe fence != UINT64_MAX && pending_uses == 0
//    && fence <= completed.
template <typename V>
class TopoCacheStore {
    struct Entry {
        uint64_t id = 0;
        V value;
        std::vector<uint64_t> trackedVas;
        bool hasTableDep = false;
        uint64_t createdDescGen = 0;
        uint64_t createdTableBufGen = 0;
        uint64_t byteSize = 0;
        uint64_t lastUsedTick = 0;
        uint64_t lastUsedFence = 0;
        uint32_t pendingUses = 0;
    };

    struct PendingRelease {
        uint64_t id = 0;
        V value;
        uint64_t lastUsedFence = 0;
        uint64_t fence = ~0ull;
        uint32_t pendingUses = 0;
        uint64_t byteSize = 0;
    };

    static uint64_t SatAdd(uint64_t a, uint64_t b) noexcept {
        return (a > ~0ull - b) ? ~0ull : a + b;
    }
    static uint64_t SatSub(uint64_t a, uint64_t b) noexcept { return (a < b) ? 0ull : a - b; }
    static uint32_t SatSub32(uint32_t a, uint32_t b) noexcept { return (a < b) ? 0u : a - b; }
    static uint32_t SatAdd32(uint32_t a, uint32_t b) noexcept {
        return (a > 0xFFFFFFFFu - b) ? 0xFFFFFFFFu : a + b;
    }

    struct InsertOutcome {
        uint64_t id = 0;
        bool inserted = false;
    };

    struct TopoPsoDynamicState {
        bool hasLastSig = false;
        TopoDynamicSig lastSig{};
        uint32_t varyingMissStreak = 0;
        uint32_t sameMissStreak = 0;
        uint32_t skipRemaining = 0;
        bool probing = false;
    };

    struct TopoDynamicDetector {
        std::unordered_map<uint64_t, TopoPsoDynamicState> states;

        bool ShouldSkip(uint64_t psoKey) noexcept {
            if (states.empty()) return false;
            auto it = states.find(psoKey);
            if (it == states.end() || it->second.skipRemaining == 0) return false;
            TopoPsoDynamicState& st = it->second;
            --st.skipRemaining;
            if (st.skipRemaining == 0) st.probing = true;
            return true;
        }
        void RecordHit(uint64_t psoKey) noexcept {
            if (!states.empty()) states.erase(psoKey);
        }
        bool RecordAllMiss(uint64_t psoKey, const TopoDynamicSig& sig) {
            if (!states.count(psoKey) && states.size() >= TOPO_DYNAMIC_MAX_PSOS) states.clear();
            TopoPsoDynamicState& st = states[psoKey];
            if (st.probing) {
                st.probing = false;
                st.skipRemaining = TOPO_DYNAMIC_SKIP_COOLDOWN;
                st.varyingMissStreak = 0;
                st.sameMissStreak = 1;
                st.lastSig = sig;
                st.hasLastSig = true;
                return true;
            }
            if (st.hasLastSig && st.lastSig == sig) {
                st.varyingMissStreak = 0;
                if (st.sameMissStreak != 0xFFFFFFFFu) ++st.sameMissStreak;
            } else {
                st.lastSig = sig;
                st.hasLastSig = true;
                if (st.varyingMissStreak != 0xFFFFFFFFu) ++st.varyingMissStreak;
                st.sameMissStreak = 1;
            }
            if (st.varyingMissStreak >= TOPO_DYNAMIC_MISS_THRESHOLD ||
                st.sameMissStreak >= TOPO_DYNAMIC_SAME_MISS_THRESHOLD) {
                st.varyingMissStreak = 0;
                st.sameMissStreak = 0;
                st.skipRemaining = TOPO_DYNAMIC_SKIP_COOLDOWN;
                st.probing = false;
                return true;
            }
            return false;
        }
        void ClearPso(uint64_t psoKey) noexcept {
            if (!states.empty()) states.erase(psoKey);
        }
        void ClearAll() noexcept {
            if (!states.empty()) states.clear();
        }
    };

    static bool EntryIsDirect(bool hasTableDep, const std::vector<uint64_t>& trackedVas) noexcept {
        return !hasTableDep && !trackedVas.empty();
    }

    std::unordered_map<TopologyCacheKey, Entry, TopologyCacheKeyHash> entries_;
    std::vector<PendingRelease> pendingRelease_;
    uint64_t nextId_ = 0;
    uint64_t maxBytes_ = kMinTopoEntryBytes;
    uint64_t activeBytes_ = 0;
    uint64_t pendingBytes_ = 0;
    // Highest completed fence observed through DrainReleased. Antes del primer
    // drain no hay valor: ninguna entrada es evictable sin observacion explicita.
    std::optional<uint64_t> lastCompletedFence_;
    uint64_t tick_ = 0;
    uint64_t seenAllGen_ = 0;
    uint64_t seenPendingSeq_ = 0;
    uint64_t seenDescGen_ = 0;
    uint64_t seenTableBufGen_ = 0;
    uint64_t staleTableMisses_ = 0;
    bool lastLookupInvalidatedTable_ = false;
    TopoDynamicDetector topoDynamic_;
    uint64_t lowHitNewAnalyses_ = 0;
    uint64_t lowHitProbeDispatches_ = 0;

    uint64_t AllocId() noexcept {
        for (;;) {
            ++nextId_;
            if (nextId_ != 0) return nextId_;
        }
    }

    static bool EntrySafeToDrop(const std::optional<uint64_t>& lastCompleted, const Entry& e) noexcept {
        return e.pendingUses == 0 && e.lastUsedFence != ~0ull && lastCompleted.has_value() &&
               e.lastUsedFence <= *lastCompleted;
    }

    void RetireValue(uint64_t id, V&& value, uint64_t byteSize, uint64_t lastUsedFence,
                     uint32_t pendingUses) {
        const uint64_t fence = pendingUses > 0 ? ~0ull : lastUsedFence;
        pendingRelease_.push_back(
            PendingRelease{id, std::move(value), lastUsedFence, fence, pendingUses, byteSize});
        pendingBytes_ = SatAdd(pendingBytes_, byteSize);
    }

    bool RemoveActiveToPending(const TopologyCacheKey& key) {
        auto it = entries_.find(key);
        if (it == entries_.end()) return false;
        TopoActiveEntrySub(EntryIsDirect(it->second.hasTableDep, it->second.trackedVas));
        const uint64_t id = it->second.id;
        const uint64_t byteSize = it->second.byteSize;
        const uint64_t lastUsedFence = it->second.lastUsedFence;
        const uint32_t pendingUses = it->second.pendingUses;
        V value = std::move(it->second.value);
        entries_.erase(it);
        activeBytes_ = SatSub(activeBytes_, byteSize);
        RetireValue(id, std::move(value), byteSize, lastUsedFence, pendingUses);
        return true;
    }

    void InvalidateAllEntries() {
        if (entries_.empty()) return;
        const uint64_t n = static_cast<uint64_t>(entries_.size());
        std::vector<TopologyCacheKey> keys;
        keys.reserve(entries_.size());
        for (const auto& kv : entries_) keys.push_back(kv.first);
        for (const TopologyCacheKey& k : keys) (void)RemoveActiveToPending(k);
        invalidations += n;
    }

public:
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t evictions = 0;
    uint64_t invalidations = 0;

    explicit TopoCacheStore(uint64_t maxBytes) {
        maxBytes_ = maxBytes < kMinTopoEntryBytes ? kMinTopoEntryBytes : maxBytes;
        seenAllGen_ = topo_detail::LoadGlobalAllGen();
        seenPendingSeq_ = topo_detail::LoadGlobalPendingSeq();
        seenDescGen_ = topo_detail::LoadGlobalDescGen();
        seenTableBufGen_ = topo_detail::LoadGlobalTableBufGen();
    }

    TopoCacheStore(const TopoCacheStore&) = delete;
    TopoCacheStore& operator=(const TopoCacheStore&) = delete;

    size_t len() const noexcept { return entries_.size(); }
    bool empty() const noexcept { return entries_.empty(); }
    uint64_t totalBytes() const noexcept { return SatAdd(activeBytes_, pendingBytes_); }
    uint64_t maxBytes() const noexcept { return maxBytes_; }
    uint64_t activeBytes() const noexcept { return activeBytes_; }
    uint64_t pendingBytes() const noexcept { return pendingBytes_; }
    size_t PendingReleaseLen() const noexcept { return pendingRelease_.size(); }

    // Menor fence entre los valores retirados (diagnostico/tests).
    std::optional<uint64_t> PendingReleaseMinFence() const noexcept {
        std::optional<uint64_t> m;
        for (const auto& p : pendingRelease_) {
            if (!m.has_value() || p.fence < *m) m = p.fence;
        }
        return m;
    }

    // Incrementa pending_uses en la instancia exacta `id` (activa o retirada).
    // No-op si `id` es desconocido.
    void MarkUsed(uint64_t id) {
        if (id == 0) return;
        for (auto& kv : entries_) {
            if (kv.second.id == id) {
                kv.second.pendingUses = SatAdd32(kv.second.pendingUses, 1u);
            }
        }
        for (auto& p : pendingRelease_) {
            if (p.id == id) {
                p.pendingUses = SatAdd32(p.pendingUses, 1u);
                p.fence = ~0ull;
            }
        }
    }

    // Sella una submission: para cada (entry_id, use_count) decrementa
    // pending_uses de esa instancia exacta y actualiza
    // last_used_fence = max(last_used_fence, fence). Una entrada retirada
    // bloqueada en UINT64_MAX pasa a liberable cuando llega a 0 usos.
    void SealSubmission(const std::vector<std::pair<uint64_t, uint32_t>>& uses, uint64_t fence) {
        const uint64_t f = fence < 1ull ? 1ull : fence;
        for (const auto& uc : uses) {
            const uint64_t id = uc.first;
            const uint32_t count = uc.second;
            if (id == 0 || count == 0) continue;
            for (auto& kv : entries_) {
                if (kv.second.id == id) {
                    if (f > kv.second.lastUsedFence) kv.second.lastUsedFence = f;
                    kv.second.pendingUses = SatSub32(kv.second.pendingUses, count);
                }
            }
            for (auto& p : pendingRelease_) {
                if (p.id == id) {
                    if (f > p.lastUsedFence) p.lastUsedFence = f;
                    p.pendingUses = SatSub32(p.pendingUses, count);
                    if (p.fence == ~0ull && p.pendingUses == 0) p.fence = p.lastUsedFence;
                }
            }
        }
    }

    // Cancela `count` usos pendientes de la instancia exacta `id` (CL reseteada
    // sin enviar). Si retirada llega a 0 usos su fence pasa a last_used_fence.
    void CancelPendingUse(uint64_t id, uint32_t count) {
        if (id == 0 || count == 0) return;
        for (auto& kv : entries_) {
            if (kv.second.id == id) kv.second.pendingUses = SatSub32(kv.second.pendingUses, count);
        }
        for (auto& p : pendingRelease_) {
            if (p.id == id) {
                p.pendingUses = SatSub32(p.pendingUses, count);
                if (p.fence == ~0ull && p.pendingUses == 0) p.fence = p.lastUsedFence;
            }
        }
    }

    // Fuerza el retiro de la instancia activa exacta `id` (CL que creo la
    // entrada se resetea sin enviar). No afecta a otras instancias con la
    // misma key. Devuelve true si estaba activa y se retiro.
    bool ForceRetireId(uint64_t id, const char* /*reason*/ = nullptr) {
        if (id == 0) return false;
        TopologyCacheKey key{};
        bool found = false;
        for (const auto& kv : entries_) {
            if (kv.second.id == id) {
                key = kv.first;
                found = true;
                break;
            }
        }
        if (!found) return false;
        if (!RemoveActiveToPending(key)) return false;
        ++invalidations;
        return true;
    }

    // v0.10.13/14: diagnosticos y detector dinamico.
    uint64_t StaleTableMisses() const noexcept { return staleTableMisses_; }
    bool LastLookupInvalidatedTable() const noexcept { return lastLookupInvalidatedTable_; }
    void ResetDynamicDetectorForTest() noexcept { topoDynamic_.ClearAll(); }
    bool TopoDynamicShouldSkip(uint64_t psoKey) noexcept { return topoDynamic_.ShouldSkip(psoKey); }
    void TopoDynamicRecordHit(uint64_t psoKey) noexcept { topoDynamic_.RecordHit(psoKey); }
    uint64_t RetireActiveForPso(uint64_t psoKey) {
        std::vector<TopologyCacheKey> keys;
        for (const auto& kv : entries_) {
            if (kv.first.psoKey == psoKey) keys.push_back(kv.first);
        }
        uint64_t count = 0;
        for (const TopologyCacheKey& k : keys) {
            if (RemoveActiveToPending(k)) ++count;
        }
        if (count != 0) invalidations += count;
        return count;
    }
    void TopoDynamicRecordAllMiss(uint64_t psoKey, const TopoDynamicSig& sig) {
        if (topoDynamic_.RecordAllMiss(psoKey, sig)) (void)RetireActiveForPso(psoKey);
    }
    bool LowHitNewAnalysisAllowed(bool analysisCached) noexcept {
        if (analysisCached || hits != 0) return true;
        if (lowHitNewAnalyses_ < TOPO_LOW_HIT_ANALYSIS_BUDGET) return true;
        return LowHitProbeTick();
    }
    bool LowHitProbeDispatch() noexcept {
        if (hits != 0) return true;
        return LowHitProbeTick();
    }
    bool LowHitProbeTick() noexcept {
        ++lowHitProbeDispatches_;
        if (lowHitProbeDispatches_ >= TOPO_LOW_HIT_REPROBE_INTERVAL) {
            lowHitProbeDispatches_ = 0;
            return true;
        }
        return false;
    }
    void NoteLowHitNewAnalysis() noexcept {
        if (hits == 0 && lowHitNewAnalyses_ != ~0ull) ++lowHitNewAnalyses_;
    }
    size_t TopoDynamicTrackedPsos() const noexcept { return topoDynamic_.states.size(); }
    std::optional<bool> ActiveHasTableDep(const TopologyCacheKey& key) const noexcept {
        auto it = entries_.find(key);
        if (it == entries_.end()) return std::nullopt;
        return it->second.hasTableDep;
    }

    // Retiene un valor que no pudo insertarse (presion de presupuesto) pero
    // cuyos recursos GPU referencia la CL en grabacion. Devuelve el id nuevo;
    // la entrada queda pendiente con 1 uso sin sellar (fence UINT64_MAX).
    uint64_t HoldRetired(const TopologyCacheKey& /*key*/, V&& value, uint64_t byteSize) {
        const uint64_t cost = byteSize < kMinTopoEntryBytes ? kMinTopoEntryBytes : byteSize;
        const uint64_t id = AllocId();
        pendingRelease_.push_back(PendingRelease{id, std::move(value), 0, ~0ull, 1u, cost});
        pendingBytes_ = SatAdd(pendingBytes_, cost);
        return id;
    }

    // Libera valores retirados cuyo fence completo (fence == 0 || fence <=
    // completed) y sin usos pendientes. Los bloqueados en UINT64_MAX esperan a
    // SealSubmission/CancelPendingUse.
    size_t DrainReleased(uint64_t completedFence) {
        if (!lastCompletedFence_.has_value() || completedFence > *lastCompletedFence_) {
            lastCompletedFence_ = completedFence;
        }
        if (pendingRelease_.empty()) return 0;
        const size_t before = pendingRelease_.size();
        std::vector<PendingRelease> kept;
        kept.reserve(before);
        for (auto& p : pendingRelease_) {
            const bool releasable =
                p.pendingUses == 0 && p.fence != ~0ull && (p.fence == 0 || p.fence <= completedFence);
            if (releasable) {
                pendingBytes_ = SatSub(pendingBytes_, p.byteSize);
                // p.value se destruye al salir del scope.
            } else {
                kept.push_back(std::move(p));
            }
        }
        pendingRelease_ = std::move(kept);
        return before - pendingRelease_.size();
    }

    // Suelta todos los valores retenidos (teardown/reset de dispositivo).
    void ClearPendingRelease() {
        pendingRelease_.clear();
        pendingBytes_ = 0;
        topoDynamic_.ClearAll();
    }

    // Devuelve true si `key` esta actualmente en el mapa activo.
    bool ContainsActive(const TopologyCacheKey& key) const noexcept {
        return entries_.find(key) != entries_.end();
    }

    // Devuelve true si `key` es una entrada activa cuyos usos no dependen de
    // generaciones de descriptores/tablas (hit estable para planificacion).
    bool ActiveIsTableIndependent(const TopologyCacheKey& key) const noexcept {
        auto it = entries_.find(key);
        return it != entries_.end() && !it->second.hasTableDep;
    }

    // Puerta estricta de admision no mutante para un lote de chunks. Solo las
    // entradas activas ya completadas fuera de `touchedKeys` son evictables;
    // los bytes pendientes nunca son reclamables.
    bool CanAdmitBatch(const std::vector<TopologyCacheKey>& touchedKeys, uint64_t newBytes) const {
        if (newBytes == 0) return true;
        if (newBytes > maxBytes_) return false;
        if (SatAdd(pendingBytes_, newBytes) > maxBytes_) return false;
        const uint64_t total = SatAdd(SatAdd(activeBytes_, pendingBytes_), newBytes);
        if (total <= maxBytes_) return true;
        const uint64_t need = total - maxBytes_;
        uint64_t evictable = 0;
        for (const auto& kv : entries_) {
            bool touched = false;
            for (const TopologyCacheKey& tk : touchedKeys) {
                if (tk == kv.first) {
                    touched = true;
                    break;
                }
            }
            if (!touched && EntrySafeToDrop(lastCompletedFence_, kv.second)) {
                evictable = SatAdd(evictable, kv.second.byteSize);
            }
        }
        return evictable >= need;
    }

    void SyncGlobalInvalidations() {
        const uint64_t allGen = topo_detail::LoadGlobalAllGen();
        if (allGen != seenAllGen_) {
            seenAllGen_ = allGen;
            // Global invalidation retires entries but keeps the adaptive detector.
            InvalidateAllEntries();
        }
        const uint64_t descGen = topo_detail::LoadGlobalDescGen();
        const uint64_t tbGen = topo_detail::LoadGlobalTableBufGen();
        if (descGen != seenDescGen_ || tbGen != seenTableBufGen_) {
            seenDescGen_ = descGen;
            seenTableBufGen_ = tbGen;
            std::vector<TopologyCacheKey> stale;
            for (const auto& kv : entries_) {
                if (kv.second.hasTableDep &&
                    (kv.second.createdDescGen != descGen || kv.second.createdTableBufGen != tbGen)) {
                    stale.push_back(kv.first);
                }
            }
            uint64_t count = 0;
            for (const TopologyCacheKey& k : stale) {
                if (RemoveActiveToPending(k)) ++count;
            }
            if (count != 0) invalidations += count;
        }
        const uint64_t seq = topo_detail::LoadGlobalPendingSeq();
        if (seq != seenPendingSeq_) {
            seenPendingSeq_ = seq;
            std::vector<std::pair<uint64_t, uint64_t>> ranges;
            std::vector<uint64_t> psos;
            topo_detail::DrainPendingInvalidations(&ranges, &psos);
            for (const auto& r : ranges) InvalidateVaRange(r.first, r.second);
            for (uint64_t pk : psos) InvalidatePso(pk);
        }
        // Re-chequear all_gen tras drenar rangos pendientes.
        const uint64_t allGenPost = topo_detail::LoadGlobalAllGen();
        if (allGenPost != seenAllGen_) {
            seenAllGen_ = allGenPost;
            InvalidateAllEntries();
        }
    }

    // Busca la entrada activa para `key` y devuelve (entry_id, valor mutable).
    std::pair<uint64_t, V*> GetMutWithId(const TopologyCacheKey& key) {
        lastLookupInvalidatedTable_ = false;
        const uint64_t descGen = topo_detail::LoadGlobalDescGen();
        const uint64_t tbGen = topo_detail::LoadGlobalTableBufGen();
        auto it = entries_.find(key);
        if (it != entries_.end() && it->second.hasTableDep &&
            (it->second.createdDescGen != descGen || it->second.createdTableBufGen != tbGen)) {
            TopoActiveEntrySub(EntryIsDirect(it->second.hasTableDep, it->second.trackedVas));
            const uint64_t id = it->second.id;
            const uint64_t byteSize = it->second.byteSize;
            const uint64_t lastUsedFence = it->second.lastUsedFence;
            const uint32_t pendingUses = it->second.pendingUses;
            V value = std::move(it->second.value);
            entries_.erase(it);
            activeBytes_ = SatSub(activeBytes_, byteSize);
            ++invalidations;
            ++misses;
            ++staleTableMisses_;
            lastLookupInvalidatedTable_ = true;
            RetireValue(id, std::move(value), byteSize, lastUsedFence, pendingUses);
            return {0, nullptr};
        }
        if (it != entries_.end()) {
            ++tick_;
            it->second.lastUsedTick = tick_;
            ++hits;
            lowHitNewAnalyses_ = 0;
            lowHitProbeDispatches_ = 0;
            return {it->second.id, &it->second.value};
        }
        ++misses;
        return {0, nullptr};
    }

    V* Get(const TopologyCacheKey& key) { return GetMutWithId(key).second; }

    // Intenta insertar en la cache activa. Solo evicta entradas ya seguras
    // (pending_uses==0 y last_used_fence <= last_completed_fence); el resto es
    // un no-op conservador. Si `value` se rechaza no se mueve (el llamador
    // conserva su valor).
    struct InsertResult {
        bool ok = false;
        uint64_t id = 0;
        V value{};
    };

    InsertResult InsertCheckedCore(const TopologyCacheKey& key, V&& value, std::vector<uint64_t>&& trackedVas,
                                   bool hasTableDep, uint64_t byteSize, const InvSnapshot& inv,
                                   bool countsPrepublished) {
        const bool direct = EntryIsDirect(hasTableDep, trackedVas);
        if (!countsPrepublished) TopoActiveEntryAdd(direct);
        InsertResult res = InsertCheckedInner(key, std::move(value), std::move(trackedVas), hasTableDep,
                                              byteSize, inv);
        if (!res.ok) TopoActiveEntrySub(direct);
        return res;
    }

    InsertResult InsertCheckedInner(const TopologyCacheKey& key, V&& value,
                                    std::vector<uint64_t>&& trackedVas, bool hasTableDep,
                                    uint64_t byteSize, const InvSnapshot& inv) {
        const uint64_t cost = byteSize < kMinTopoEntryBytes ? kMinTopoEntryBytes : byteSize;
        if (cost > maxBytes_) return InsertResult{false, 0, std::move(value)};
        uint64_t active = activeBytes_;
        uint64_t pending = pendingBytes_;

        auto oldIt = entries_.find(key);
        if (oldIt != entries_.end()) {
            TopoActiveEntrySub(EntryIsDirect(oldIt->second.hasTableDep, oldIt->second.trackedVas));
            Entry& old = oldIt->second;
            active = SatSub(active, old.byteSize);
            pending = SatAdd(pending, old.byteSize);
            const uint64_t fence = old.pendingUses > 0 ? ~0ull : old.lastUsedFence;
            PendingRelease pr{};
            pr.id = old.id;
            pr.value = std::move(old.value);
            pr.lastUsedFence = old.lastUsedFence;
            pr.fence = fence;
            pr.pendingUses = old.pendingUses;
            pr.byteSize = old.byteSize;
            entries_.erase(oldIt);
            pendingRelease_.push_back(std::move(pr));
        }

        if (SatAdd(pending, cost) > maxBytes_) {
            activeBytes_ = active;
            pendingBytes_ = pending;
            return InsertResult{false, 0, std::move(value)};
        }

        if (SatAdd(SatAdd(active, pending), cost) > maxBytes_) {
            const uint64_t need = SatAdd(SatAdd(active, pending), cost) - maxBytes_;
            struct Cand {
                uint64_t tick;
                TopologyCacheKey key;
                uint64_t size;
            };
            std::vector<Cand> cands;
            cands.reserve(entries_.size());
            for (const auto& kv : entries_) {
                if (EntrySafeToDrop(lastCompletedFence_, kv.second)) {
                    cands.push_back(Cand{kv.second.lastUsedTick, kv.first, kv.second.byteSize});
                }
            }
            std::sort(cands.begin(), cands.end(),
                      [](const Cand& a, const Cand& b) { return a.tick < b.tick; });
            uint64_t freed = 0;
            std::vector<TopologyCacheKey> chosen;
            for (const Cand& c : cands) {
                if (freed >= need) break;
                freed = SatAdd(freed, c.size);
                chosen.push_back(c.key);
            }
            if (freed < need) {
                activeBytes_ = active;
                pendingBytes_ = pending;
                return InsertResult{false, 0, std::move(value)};
            }
            for (const TopologyCacheKey& k : chosen) {
                auto evIt = entries_.find(k);
                if (evIt == entries_.end()) continue;
                TopoActiveEntrySub(EntryIsDirect(evIt->second.hasTableDep, evIt->second.trackedVas));
                const uint64_t sz = evIt->second.byteSize;
                entries_.erase(evIt);
                active = SatSub(active, sz);
                ++evictions;
            }
        }
        if (SatAdd(SatAdd(active, pending), cost) > maxBytes_) {
            activeBytes_ = active;
            pendingBytes_ = pending;
            return InsertResult{false, 0, std::move(value)};
        }
        ++tick_;
        const uint64_t id = AllocId();
        activeBytes_ = SatAdd(active, cost);
        pendingBytes_ = pending;
        Entry e{};
        e.id = id;
        e.value = std::move(value);
        e.trackedVas = std::move(trackedVas);
        e.hasTableDep = hasTableDep;
        e.createdDescGen = inv.descGen;
        e.createdTableBufGen = inv.tableBufGen;
        e.byteSize = cost;
        e.lastUsedTick = tick_;
        e.lastUsedFence = 0;
        e.pendingUses = 0;
        entries_.emplace(key, std::move(e));
        // Post-insert validation: reject/rollback if invalidation raced.
        const InvSnapshot cur = CurrentInvSnapshot();
        if (cur.allGen != inv.allGen || cur.descGen != inv.descGen ||
            cur.tableBufGen != inv.tableBufGen) {
            auto inserted = entries_.find(key);
            if (inserted != entries_.end()) {
                V rolled = std::move(inserted->second.value);
                entries_.erase(inserted);
                activeBytes_ = active;
                pendingBytes_ = pending;
                return InsertResult{false, 0, std::move(rolled)};
            }
        }
        return InsertResult{true, id, V{}};
    }

    InsertOutcome InsertChecked(const TopologyCacheKey& key, V&& value, std::vector<uint64_t>&& trackedVas,
                                bool hasTableDep, uint64_t byteSize, InvSnapshot inv) {
        InsertResult r = InsertCheckedCore(key, std::move(value), std::move(trackedVas), hasTableDep,
                                           byteSize, inv, false);
        if (r.ok) return InsertOutcome{r.id, true};
        return InsertOutcome{};
    }

    // Inserta o, si el presupuesto rechaza el slot activo, retiene via
    // HoldRetired con id fresco. Devuelve (entry_id, insertedActive):
    //  - true: activa pendiente_uses==0; el llamador debe MarkUsed(id).
    //  - false: retenida con 1 uso sin sellar ya contabilizado; NO MarkUsed.
    std::pair<uint64_t, bool> InsertOrDeferFresh(const TopologyCacheKey& key, V&& value,
                                                 std::vector<uint64_t>&& trackedVas, bool hasTableDep,
                                                 uint64_t byteSize) {
        const bool direct = EntryIsDirect(hasTableDep, trackedVas);
        TopoActiveEntryAdd(direct);
        const InvSnapshot inv = CurrentInvSnapshot();
        InsertResult r = InsertCheckedCore(key, std::move(value), std::move(trackedVas), hasTableDep,
                                           byteSize, inv, true);
        if (r.ok) return {r.id, true};
        const uint64_t id = HoldRetired(key, std::move(r.value), byteSize);
        return {id, false};
    }

    std::pair<uint64_t, bool> InsertOrDefer(const TopologyCacheKey& key, V&& value,
                                            std::vector<uint64_t>&& trackedVas, bool hasTableDep,
                                            uint64_t byteSize, InvSnapshot inv) {
        InsertResult r = InsertCheckedCore(key, std::move(value), std::move(trackedVas), hasTableDep,
                                           byteSize, inv, false);
        if (r.ok) return {r.id, true};
        const uint64_t id = HoldRetired(key, std::move(r.value), byteSize);
        return {id, false};
    }

    // Wrapper historico: descarta `value` si el presupuesto rechaza la entrada.
    // Devuelve el id asignado o 0 si se rechazo.
    uint64_t Insert(const TopologyCacheKey& key, V&& value, std::vector<uint64_t>&& trackedVas,
                    bool hasTableDep, uint64_t byteSize, InvSnapshot inv) {
        InsertOutcome out = InsertChecked(key, std::move(value), std::move(trackedVas), hasTableDep, byteSize, inv);
        return out.inserted ? out.id : 0u;
    }

    void InvalidateVaRange(uint64_t va, uint64_t size) {
        const uint64_t len = size == 0 ? 1ull : size;
        const uint64_t end = SatAdd(va, len);
        std::vector<TopologyCacheKey> hitKeys;
        for (const auto& kv : entries_) {
            for (uint64_t t : kv.second.trackedVas) {
                if (t >= va && t < end) {
                    hitKeys.push_back(kv.first);
                    break;
                }
            }
        }
        uint64_t count = 0;
        for (const TopologyCacheKey& k : hitKeys) {
            if (RemoveActiveToPending(k)) ++count;
        }
        if (count != 0) invalidations += count;
    }

    void InvalidatePso(uint64_t psoKey) {
        topoDynamic_.ClearPso(psoKey);
        std::vector<TopologyCacheKey> hitKeys;
        for (const auto& kv : entries_) {
            if (kv.first.psoKey == psoKey) hitKeys.push_back(kv.first);
        }
        uint64_t count = 0;
        for (const TopologyCacheKey& k : hitKeys) {
            if (RemoveActiveToPending(k)) ++count;
        }
        if (count != 0) invalidations += count;
    }

    void InvalidateAll() {
        topoDynamic_.ClearAll();
        if (entries_.empty()) return;
        const uint64_t n = static_cast<uint64_t>(entries_.size());
        std::vector<TopologyCacheKey> keys;
        keys.reserve(entries_.size());
        for (const auto& kv : entries_) keys.push_back(kv.first);
        for (const TopologyCacheKey& k : keys) (void)RemoveActiveToPending(k);
        invalidations += n;
    }
};

// ---------------------------------------------------------------------------
// GPU Entry & Compaction Pipelines
// ---------------------------------------------------------------------------
template <typename T>
class TopoComPtr {
public:
    TopoComPtr() = default;
    ~TopoComPtr() { Reset(); }
    TopoComPtr(const TopoComPtr&) = delete;
    TopoComPtr& operator=(const TopoComPtr&) = delete;
    TopoComPtr(TopoComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    TopoComPtr& operator=(TopoComPtr&& o) noexcept {
        if (this != &o) {
            Reset();
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    T* Get() const noexcept { return p_; }
    T* operator->() const noexcept { return p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }
    void Reset() noexcept {
        if (p_) {
            p_->Release();
            p_ = nullptr;
        }
    }
    void Attach(T* p) noexcept {
        Reset();
        p_ = p;
    }
    void AttachAddRef(T* p) noexcept {
        Reset();
        p_ = p;
        if (p_) p_->AddRef();
    }

private:
    T* p_ = nullptr;
};

// Tabla pura (sin GPU) de slots del buffer READBACK de conteos del compactor.
// Cada slot tiene un token de generacion (0 = libre), fenceValue y estado
// submitted. Un slot solo puede reciclarse si fue enviado y su fence completo;
// nunca se reutiliza un slot con fence incompleta ni uno no enviado.
class TopoRbSlotTable {
public:
    struct SlotState {
        uint64_t token = 0;       // 0 = libre
        uint64_t fenceValue = 0;  // fence value estampado en MarkSubmitted
        bool submitted = false;
    };

    explicit TopoRbSlotTable(uint32_t slotCount = COMPACT_MAX_COUNT_SLOTS);

    void Reset() noexcept;
    uint32_t Capacity() const noexcept { return static_cast<uint32_t>(slots_.size()); }

    bool Reserve(uint64_t completedFv, TopoRbHandle* out) noexcept;
    bool MarkSubmitted(uint32_t slot, uint64_t token, uint64_t fenceValue) noexcept;
    bool DiscardUnsubmitted(uint32_t slot, uint64_t token) noexcept;
    bool Release(uint32_t slot, uint64_t token, uint64_t completedFv) noexcept;
    bool Owns(uint32_t slot, uint64_t token) const noexcept;
    bool IsSubmitted(uint32_t slot, uint64_t token) const noexcept;
    uint64_t FenceValue(uint32_t slot, uint64_t token) const noexcept;
    bool IsReady(uint32_t slot, uint64_t token, uint64_t completedFv) const noexcept;

private:
    bool SlotValid(uint32_t slot) const noexcept { return slot < slots_.size(); }
    uint64_t NextToken() noexcept;

    std::vector<SlotState> slots_;
    uint32_t cursor_ = 0;
    uint64_t nextToken_ = 0;
};

struct TopoGpuEntry {
    TopoComPtr<ID3D12Resource> ibRes;
    uint64_t ibVa = 0;
    uint32_t ibSizeBytes = 0;
    uint32_t ibFmt = 0;
    uint64_t argsOffset = 0;
    TopoComPtr<ID3D12Resource> dimsRes;
    uint64_t dimsVa = 0;
    // Base GPU VA del slot de 256 B con [ox,oy,oz,nx,ny,nz] en +0 (CBV compact).
    uint64_t offVa = 0;
    // Conteo exacto de indices vivos: Some(n) para noDegenerates o tras la
    // promocion asincrona del readback de COMPACT_IB_HLSL.
    std::optional<uint32_t> resolvedIndexCount;
    // Slot de readback (slot + token de generacion) mientras se espera al GPU.
    std::optional<TopoRbHandle> pendingRb;

    TopoGpuEntry() = default;
    TopoGpuEntry(const TopoGpuEntry&) = delete;
    TopoGpuEntry& operator=(const TopoGpuEntry&) = delete;
    TopoGpuEntry(TopoGpuEntry&&) noexcept = default;
    TopoGpuEntry& operator=(TopoGpuEntry&&) noexcept = default;
};

// Promocion asincrona pura del readback pendiente. No espera nunca: si el slot
// no se ha enviado o su fence no ha completado, devuelve false sin consumir ni
// liberar nada. Si el token ya no pertenece al slot (reset/reciclado), limpia
// pendingRb y marca outStale=true.
bool TryPromotePendingRb(TopoGpuEntry& entry, TopoRbSlotTable& slots, const uint32_t* countRbPtr,
                         uint64_t completedFv, bool* outStale = nullptr) noexcept;

struct TopoCompactor {
    bool tried = false;
    bool ok = false;
    TopoComPtr<ID3D12RootSignature> rs;
    TopoComPtr<ID3D12PipelineState> psoCount;
    TopoComPtr<ID3D12PipelineState> psoScan;
    TopoComPtr<ID3D12PipelineState> psoScatter;
    TopoComPtr<ID3D12Resource> countRb;
    const uint32_t* countRbPtr = nullptr;
    TopoRbSlotTable rbSlots;
};

// Deterministic 3-pass GPU index buffer compactor (runs ONLY ONCE on Cache MISS).
//
// Root signature:
// - `b0`: `{ num_prims, num_blocks, args_offset, blocks_offset }` (4 DWORD root constants)
// - `t0`: raw `R16_UINT` index buffer written by `FAST_R16_DIRECT` CS
// - `u0`: persistent destination buffer (`[0..]` compacted `R16_UINT`, `[args_offset..]`
//   `DrawIndexedArguments`, `[blocks_offset..]` per-block live counts/offsets)
inline constexpr const char* COMPACT_IB_HLSL = R"HLSL(
cbuffer Cfg : register(b0) {
    uint g_numPrims;
    uint g_numBlocks;
    uint g_argsOff;
    uint g_blocksOff;
};
ByteAddressBuffer g_src : register(t0);
RWByteAddressBuffer g_dst : register(u0);

uint LoadU16(uint idx) {
    uint byteOff = idx * 2u;
    uint w = g_src.Load(byteOff & ~3u);
    return ((byteOff & 2u) != 0u) ? (w >> 16) : (w & 0xFFFFu);
}

groupshared uint gs_data[256];

[numthreads(256, 1, 1)]
void cs_count(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint p = gid.x * 256u + tid.x;
    uint alive = 0u;
    if (p < g_numPrims) {
        uint i0 = LoadU16(p * 3u + 0u);
        uint i1 = LoadU16(p * 3u + 1u);
        uint i2 = LoadU16(p * 3u + 2u);
        if (i0 != i1 && i1 != i2 && i0 != i2) {
            alive = 1u;
        }
        // Clear destination uint words covering this triangle slot so
        // cs_scatter can pack R16_UINT deterministically via InterlockedOr.
        uint b0 = p * 6u;
        if ((p & 1u) == 0u) {
            g_dst.Store(b0, 0u);
            g_dst.Store(b0 + 4u, 0u);
        } else {
            g_dst.Store(b0 + 2u, 0u);
        }
    }
    gs_data[tid.x] = alive;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128u; s > 0u; s >>= 1u) {
        if (tid.x < s) {
            gs_data[tid.x] += gs_data[tid.x + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0u && gid.x < g_numBlocks) {
        g_dst.Store(g_blocksOff + gid.x * 4u, gs_data[0]);
    }
}

[numthreads(256, 1, 1)]
void cs_scan(uint3 tid : SV_GroupThreadID) {
    uint carry = 0u;
    uint numChunks = (g_numBlocks + 255u) / 256u;
    for (uint ch = 0u; ch < numChunks; ++ch) {
        uint bi = ch * 256u + tid.x;
        uint val = (bi < g_numBlocks) ? g_dst.Load(g_blocksOff + bi * 4u) : 0u;
        gs_data[tid.x] = val;
        GroupMemoryBarrierWithGroupSync();
        for (uint step = 1u; step < 256u; step <<= 1u) {
            uint add = (tid.x >= step) ? gs_data[tid.x - step] : 0u;
            GroupMemoryBarrierWithGroupSync();
            gs_data[tid.x] += add;
            GroupMemoryBarrierWithGroupSync();
        }
        uint excl = carry + gs_data[tid.x] - val;
        if (bi < g_numBlocks) {
            g_dst.Store(g_blocksOff + bi * 4u, excl);
        }
        carry += gs_data[255];
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0u) {
        g_dst.Store4(g_argsOff, uint4(carry * 3u, 1u, 0u, 0u));
        g_dst.Store(g_argsOff + 16u, 0u);
    }
}

[numthreads(256, 1, 1)]
void cs_scatter(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint p = gid.x * 256u + tid.x;
    uint i0 = 0u, i1 = 0u, i2 = 0u;
    uint alive = 0u;
    if (p < g_numPrims) {
        i0 = LoadU16(p * 3u + 0u);
        i1 = LoadU16(p * 3u + 1u);
        i2 = LoadU16(p * 3u + 2u);
        if (i0 != i1 && i1 != i2 && i0 != i2) {
            alive = 1u;
        }
    }
    gs_data[tid.x] = alive;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 1u; step < 256u; step <<= 1u) {
        uint add = (tid.x >= step) ? gs_data[tid.x - step] : 0u;
        GroupMemoryBarrierWithGroupSync();
        gs_data[tid.x] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    if (alive != 0u) {
        uint blockBase = g_dst.Load(g_blocksOff + gid.x * 4u);
        uint outTri = blockBase + gs_data[tid.x] - 1u;
        uint byteOff = outTri * 6u;
        uint tmp;
        if ((outTri & 1u) == 0u) {
            g_dst.InterlockedOr(byteOff, i0 | (i1 << 16), tmp);
            g_dst.InterlockedOr(byteOff + 4u, i2, tmp);
        } else {
            g_dst.InterlockedOr(byteOff - 2u, i0 << 16, tmp);
            g_dst.InterlockedOr(byteOff + 2u, i1 | (i2 << 16), tmp);
        }
    }
}
)HLSL";

}  // namespace mh::emu
