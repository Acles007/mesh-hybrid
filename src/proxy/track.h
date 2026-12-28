// Registro en runtime (solo captura; Hito 1 no emula nada):
//  - recursos (VA de buffer + tamano, flags, heap) y estado dirty/writes
//  - root signatures (hash SHA-256 del blob) y layout de parametros
//  - PSOs mesh (hashes MS/PS/AS, root sig) y command signatures mesh
//  - estado por command list (PSO, root signature, root args, IB/VB, topologia)
//  - heaps de descriptores y vistas buffer (para resolver descriptor tables)
//  - emision de eventos 'pso', 'command_signature', 'dispatch_mesh',
//    'execute_indirect_mesh' y 'buffer_write' en logs/capture.jsonl.
// Todo O(1) por VA/puntero con unordered_map + shared_mutex; sin AddRef/Release
// sobre objetos del juego (las claves son void* sin conteo de referencias).
#pragma once

#include <d3d12.h>

#include <atomic>
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "emu_logic.h"

namespace mh {
namespace emu {
// Hotfix v0.10.9 (paridad Rust track.rs EMU_SCRATCH_READ): estado de lectura
// del recurso scratch compartido por toda secuencia emulada (inicio y fin).
inline constexpr D3D12_RESOURCE_STATES kEmuScratchRead =
    D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
    D3D12_RESOURCE_STATE_COPY_SOURCE;

// Hotfix v0.10.8 (paridad Rust topo_cache::TopologyCacheKey): identidad de un
// chunk cacheado por `TopologyCache`. Se define aqui (dentro de mh::emu) para
// que ClState pueda registrar usos/creaciones (key, entry_id) sin ciclo de
// cabeceras topo_cache.h <-> track.h.
struct TopologyCacheKey {
    uint64_t psoKey = 0;
    uint32_t ox = 0;
    uint32_t oy = 0;
    uint32_t oz = 0;
    uint32_t nx = 0;
    uint32_t ny = 0;
    uint32_t nz = 0;
    uint64_t depsHash = 0;

    bool operator==(const TopologyCacheKey& o) const noexcept {
        return psoKey == o.psoKey && ox == o.ox && oy == o.oy && oz == o.oz && nx == o.nx && ny == o.ny &&
               nz == o.nz && depsHash == o.depsHash;
    }
};
}  // namespace emu
namespace track {

inline constexpr UINT kMaxRootParams = 64;
inline constexpr UINT kMaxConstDwords = 1024;

// Estado por command list compartido con el modulo de emulacion (Hito 3).
struct RootArg {
    enum Kind : uint8_t { None = 0, Table, Consts, Cbv, Srv, Uav } kind = None;
    uint64_t value = 0;
    std::vector<UINT> consts;
};

// v0.10.10: delta-binding stores both tracked arg and effective shrunk CBV VA.
struct BoundRootArg {
    RootArg arg;
    uint64_t va = 0;
};

// v0.10.10: per-CL cache of a 256-byte upload slot holding a shrunk CBV payload.
struct ShrinkCbCacheEntry {
    uint32_t gfxIdx = 0;
    uint32_t numDwords = 0;
    std::vector<uint32_t> vals;
    uint32_t slot = 0;
    uint64_t reservaId = 0;
    uint64_t va = 0;
};

struct BindState {
    void* rs = nullptr;
    std::vector<RootArg> args;
    void reset(void* r) {
        rs = r;
        args.clear();
        // conserva capacidad acotada por kMaxRootParams (64)
    }
    RootArg* at(UINT i) {
        if (i >= kMaxRootParams) return nullptr;
        if (args.size() <= i) args.resize((size_t)i + 1);
        return &args[i];
    }
};

struct ClState {
    void* pso = nullptr;
    uint32_t topo = 0;
    bool hasIb = false;
    D3D12_INDEX_BUFFER_VIEW ib{};
    std::vector<std::pair<UINT, D3D12_VERTEX_BUFFER_VIEW>> vbs;
    BindState gfx, cmp;
    // Hito 3 (M1): clave ID3D12Device* (misma que indexa DevState::map) del
    // dispositivo emulado, y slots del upload ring reservados por esta
    // grabacion; el estado fisico del scratch vive por DISPOSITIVO (EmuDevice),
    // no por command list (C3).
    void* emuDevice = nullptr;
    // Hito 4 (residual Medio): cada slot reservado lleva reservaId/ownerGen
    // monotono para que OnClReset no libere un slot re-reservado por otra CL.
    std::vector<emu::UploadSlotRef> emuUploadSlots;
    // Hotfix v0.10.9 (Bloque 2, paridad Rust track.rs): scratch POR CL.
    // `emuScratchState` es el estado fisico (single-state) del recurso scratch
    // para ESTA command list; toda secuencia emulada empieza y termina en
    // kEmuScratchRead, valida en cualquier orden de submission sobre la unica
    // cola (multiQueueDisabled). El recurso se crea ya en kEmuScratchRead.
    D3D12_RESOURCE_STATES emuScratchState = emu::kEmuScratchRead;
    // Slot FAST/compacted propiedad de esta CL (kScratchNoSlot = ninguno).
    uint32_t emuScratchFastSlot = emu::kScratchNoSlot;
    uint64_t emuScratchFastOwnerGen = 0;
    // Bases FALLBACK propiedad de esta CL (indexadas por item del batch).
    std::vector<uint64_t> emuScratchFallbackBases;
    // v0.10.13: runs FAST compactos (slot_start, slot_len) reutilizables.
    std::vector<emu::ScratchSlotRun> emuScratchSlotRuns;
    uint64_t emuScratchSlotRunsGen = 0;
    size_t emuScratchSlotReuseCursor = 0;
    bool emuPendingHasNonfastAlloc = false;
    // true cuando esta CL posee la reserva exclusiva AS (base 0).
    bool emuScratchAsOwned = false;
    // v0.10.13: owner scratch (incluidos runs grandes/fallback) que debe sellarse.
    bool emuScratchHasOwner = false;
    // Generacion de grabacion: se incrementa en OnCmdReset y emuUploadReset
    // (no en ClearState ni Close) para aislar owners de grabaciones previas
    // del mismo ClState.id (que puede seguir en vuelo en la GPU).
    uint64_t emuScratchGen = 1;
    // Hito 6: estado GPU de los buffers auxiliares del proxy (registros
    // normalizados para pCountBuffer y record combinado prefijo+DrawIndexed).
    D3D12_RESOURCE_STATES emuNormStateAfter = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES emuDrawRecStateAfter = D3D12_RESOURCE_STATE_COMMON;
    bool emuTouchedNorm = false;
    bool emuTouchedDrawRec = false;
    // Hito 5A: version monotona del estado de grabacion (PSO, root signature,
    // root args, IB/VB, topologia y resets). Las caches por ClState del hot
    // path de DispatchMesh se invalidan comparando esta version.
    uint64_t stateVer = 0;
    // Identidad unica del ClState (evita falsos aciertos por reutilizacion de
    // direccion en caches thread-local que guardan solo punteros).
    uint64_t id = NextId();
    static uint64_t NextId() {
        static std::atomic<uint64_t> n{0};
        return n.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    // Hito 7 Fase 1: dirty-tracking del estado emulado en la CL (evita
    // re-enlazar RS/root args/SRV/UAV/IB/topo y restaurar estado entre
    // DispatchMesh consecutivos). Se vacia via FlushEmuStateIfActive antes de
    // cualquier draw/dispatch/executeIndirect no-mesh del juego.
    bool emuActive = false;
    // Hotfix v0.10.6 (paridad Rust v0.10.7): estado del driver mutado por
    // emulacion (root signature, bindings, PSO, IB, topologia) pendiente de
    // restaurar antes de que el host reutilice esa etapa. Se limpian en
    // emuDirtyReset()/fullReset()/OnCmdClose()/OnCmdSetRootSignature().
    bool compute_state_dirty = false;
    bool graphics_state_dirty = false;
    bool emuBoundTopoTri = false;
    bool emuBoundOffValid = false;
    uint32_t emuBoundIbSize = 0;
    uint32_t emuBoundIbFmt = 0;
    UINT emuBoundOff[6]{};
    void* emuBoundComputeRs = nullptr;
    void* emuBoundGfxRs = nullptr;
    uint64_t emuBoundArgsVer = 0;
    uint64_t emuBoundScratchVA = 0;
    void* emuBoundGfxPso = nullptr;
    void* emuBoundComputePso = nullptr;
    // Hotfix v0.10.10: delta-binding cache con VA efectivo del CBV shrink.
    std::vector<BoundRootArg> emuBoundGfxArgs;
    std::vector<BoundRootArg> emuBoundCmpArgs;
    std::vector<ShrinkCbCacheEntry> emuShrinkCbCache;

    // Cache compacta por CL de la seleccion de variante (estado/stateVer/psoGen)
    // sin asignaciones en heap por draw.
    bool emuVariantCacheValid = false;
    uint64_t emuVariantStateVer = 0;
    void* emuVariantPso = nullptr;
    uint64_t emuVariantPsoGen = 0;
    bool emuVariantValidGroup = false;
    bool emuVariantIndexEvidence = false;
    uint32_t emuVariantInferredIndexSize = 0;
    bool emuVariantIndexMismatch = false;
    int32_t emuVariantChoice = 0;
    // Cache EmuPso por CL con generacion global del mapa de PSOs emulados
    // (sin lock/busqueda en pso_map por draw). emuPsoHold mantiene viva la
    // instancia mientras siga siendo la cacheada.
    void* emuPsoKey = nullptr;
    std::shared_ptr<void> emuPsoHold;
    uint64_t emuPsoGen = 0;
    // Cache del EmuDevice* de esta CL (sin GetDevice/FindEmuDevice por draw).
    void* emuDeviceCached = nullptr;

    // Hito 8A: cola diferida para Barrier Fusion (CS_1..CS_N -> 1 barrera -> VS_1..VS_N).
    struct PendingDispatch {
        uint64_t meshGroupId = 0;
        uint64_t layoutHash = 0;
        void* computeRs = nullptr;
        void* gfxRs = nullptr;
        void* csPso = nullptr;
        void* gfxPso = nullptr;
        UINT emuUav = 0;
        UINT emuSrv = 0;
        UINT emuArgsGfx = 0;
        UINT emuArgsCompute = 0;
        UINT emuOffGfx = 0;
        UINT emuOffCompute = 0;
        bool offIsCbv = false;
        uint64_t offVa = 0;
        bool isLine = false;
        bool compacted = false;
        bool indexOnly = false;
        uint32_t ibFmt = 0;
        uint32_t idxRegion = 0;
        uint32_t maxPrims = 0;
        UINT nx = 0;
        UINT ny = 0;
        UINT nz = 0;
        UINT ox = 0;
        UINT oy = 0;
        UINT oz = 0;
        uint64_t dimsVa = 0;
        std::shared_ptr<const std::vector<int32_t>> gfxParamMap;
        std::shared_ptr<const std::vector<int32_t>> computeParamMap;
        // Hotfix v0.10.9: (orig_idx, num_dwords) 32BIT_CONSTANTS convertidos a
        // root CBV en la variante GFX + VAs de slots dedicados del upload ring.
        std::shared_ptr<const std::vector<std::pair<uint32_t, uint32_t>>> gfxCbvShrink;
        std::vector<std::pair<UINT, uint64_t>> shrinkCbVas;
        emu::ScratchSlotAlloc slotAlloc{};
        uint64_t scratchSlotVa = 0;
        bool hasGfxArgsOverride = false;
        BindState gfxArgsOverride;
        uint64_t stateVer = 0;
        bool hasGameUav = false;
        bool isFast = false;
    };
    std::vector<PendingDispatch> pendingDispatches;
    std::vector<emu::ScratchSlotAlloc> pendingAllocs;
    uint64_t pendingLastStateVer = 0;
    bool hasPendingDispatches = false;

    // Hito 9 (Hito 6 Rust): muestras del profiler GPU opt-in grabadas en esta
    // CL (MESH_HYBRID_PROFILE_GPU=1). Se recogen en ExecuteCommandLists y se
    // limpian en Reset.
    struct ProfSample {
        uint32_t slot = 0;
        uint32_t nx = 0;
        uint32_t ny = 0;
        uint32_t nz = 0;
        bool fused = false;
    };
    std::vector<ProfSample> profSamples;
    // Hito 9 (Bloque 2): slots de readback asincrono del TopologyCache
    // (slot, token de generacion) reservados por esta grabacion.
    std::vector<std::pair<uint32_t, uint64_t>> topoRbSlots;
    // Hotfix v0.10.8 (paridad Rust track.rs): usos/creaciones de entradas del
    // TopologyCache como pares (key, entry_id) unicos + conteo de usos por id.
    // El id monotono identifica la instancia exacta (dos entradas con la misma
    // key tras invalidacion tienen ids distintos); Reset/Destroy sin enviar
    // retira solo las instancias creadas y cancela solo las usadas por esta CL.
    std::vector<std::pair<emu::TopologyCacheKey, uint64_t>> topoUsed;
    std::unordered_map<uint64_t, uint32_t> topoUsedCounts;
    std::vector<std::pair<emu::TopologyCacheKey, uint64_t>> topoCreated;
    std::unordered_set<uint64_t> topoUsedSet;
    std::unordered_set<uint64_t> topoCreatedSet;
    // Hotfix v0.10.5 (paridad Rust v0.10.6): la CL uso Enhanced Barriers
    // (ID3D12GraphicsCommandList7::Barrier); TopologyCache se desactiva
    // fail-safe para no mezclar barreras legacy/enhanced en la misma CL.
    bool enhancedBarriersSeen = false;
    // v0.10.14: bypass per-CL por misses consecutivos de TopologyCache.
    uint32_t topoMissStreak = 0;
    bool topoAutoBypass = false;

    void noteTopoHit() noexcept {
        topoMissStreak = 0;
        topoAutoBypass = false;
    }
    void noteTopoAllMiss() noexcept {
        if (topoAutoBypass) return;
        if (topoMissStreak != 0xFFFFFFFFu) ++topoMissStreak;
        if (topoMissStreak >= 4u) topoAutoBypass = true;
    }
    void emuInvalidateAllBindings() noexcept {
        emuBoundTopoTri = false;
        emuBoundOffValid = false;
        emuBoundIbSize = 0;
        emuBoundIbFmt = 0;
        std::memset(emuBoundOff, 0, sizeof(emuBoundOff));
        emuBoundGfxPso = nullptr;
        emuBoundComputePso = nullptr;
        emuBoundComputeRs = nullptr;
        emuBoundGfxRs = nullptr;
        emuBoundArgsVer = 0;
        emuBoundScratchVA = 0;
        emuBoundGfxArgs.clear();
        emuBoundCmpArgs.clear();
    }

    // Registra un uso de la instancia `id` (paridad Rust note_topo_used).
    // Devuelve true si fue el primer uso de `id` en esta grabacion.
    bool noteTopoUsed(const emu::TopologyCacheKey& key, uint64_t entryId) {
        if (entryId == 0) return false;
        if (topoUsedSet.insert(entryId).second) {
            topoUsed.emplace_back(key, entryId);
            topoUsedCounts[entryId] = 1u;
            return true;
        }
        auto it = topoUsedCounts.find(entryId);
        if (it == topoUsedCounts.end()) {
            topoUsedCounts.emplace(entryId, 1u);
        } else if (it->second != 0xFFFFFFFFu) {
            ++it->second;
        }
        return false;
    }
    uint32_t topoUsedCount(uint64_t entryId) const noexcept {
        auto it = topoUsedCounts.find(entryId);
        return it == topoUsedCounts.end() ? 0u : it->second;
    }
    void noteTopoCreated(const emu::TopologyCacheKey& key, uint64_t entryId) {
        if (entryId != 0 && topoCreatedSet.insert(entryId).second) topoCreated.emplace_back(key, entryId);
    }
    void clearTopoKeys() {
        topoUsed.clear();
        topoUsedCounts.clear();
        topoCreated.clear();
        topoUsedSet.clear();
        topoCreatedSet.clear();
    }

    void bump() { ++stateVer; }

    void bumpScratchGen() noexcept {
        emuScratchGen = emuScratchGen + 1ull;
        if (emuScratchGen == 0ull) emuScratchGen = 1ull;
    }

    void emuDirtyReset() noexcept;
    void clearPendingDispatches() noexcept;

    void fullReset(void* p) {
        pso = p;
        topo = 0;
        hasIb = false;
        ib = {};
        vbs.clear();
        gfx.reset(nullptr);
        cmp.reset(nullptr);
        clearPendingDispatches();
        emuDirtyReset();
        enhancedBarriersSeen = false;
        topoMissStreak = 0;
        topoAutoBypass = false;
        emuScratchState = emu::kEmuScratchRead;
        bump();
        // emuUploadSlots/emuDevice se conservan tras Close para que el hook de
        // ExecuteCommandLists asigne el fence; Reset/ClearState los limpian via
        // emu::OnClReset() antes de llamar a este reset.
    }
    void emuUploadReset() {
        emuDevice = nullptr;
        emuUploadSlots.clear();
        emuScratchState = emu::kEmuScratchRead;
        emuScratchFastSlot = emu::kScratchNoSlot;
        emuScratchFastOwnerGen = 0;
        emuScratchFallbackBases.clear();
        emuScratchSlotRuns.clear();
        emuScratchSlotRunsGen = 0;
        emuScratchSlotReuseCursor = 0;
        emuPendingHasNonfastAlloc = false;
        emuScratchAsOwned = false;
        emuScratchHasOwner = false;
        emuShrinkCbCache.clear();
        bumpScratchGen();
        emuNormStateAfter = D3D12_RESOURCE_STATE_COMMON;
        emuDrawRecStateAfter = D3D12_RESOURCE_STATE_COMMON;
        emuTouchedNorm = false;
        emuTouchedDrawRec = false;
        clearPendingDispatches();
        profSamples.clear();
        topoRbSlots.clear();
        clearTopoKeys();
        emuDirtyReset();
        enhancedBarriersSeen = false;
        topoMissStreak = 0;
        topoAutoBypass = false;
    }
};

// Hotfix v0.10.9 (Bloque 3, paridad Rust cl_stage_emu_flags): flags por etapa.
struct StageEmuFlags {
    bool graphics = false;
    bool compute = false;
};
// Devuelve los flags dirty/activos por etapa de la CL con una sola busqueda
// (cache TLS) y sin locks globales.
StageEmuFlags ClStageEmuFlags(void* cl) noexcept;
bool ClEmuGraphicsActive(void* cl) noexcept;
bool ClEmuComputeActive(void* cl) noexcept;

// Hito 7 Fase 1: contador global de CLs con emuActive=true (fast-path de 1 load).
bool AnyEmuActive() noexcept;
void SetEmuActive(ClState& s, bool active) noexcept;
// Hito 8A: contador global de CLs con pendingDispatches no vacio.
bool AnyPendingDispatches() noexcept;
void SetHasPendingDispatches(ClState& s, bool has) noexcept;

// Devuelve (creando si hace falta) el estado O(1) de la command list.
// Nunca lanza; thread-safe via shared_ptr y mapa protegido por shared_mutex.
std::shared_ptr<ClState> GetClState(void* cl) noexcept;
// Lookup sin crear (para hooks de ejecucion/logging).
std::shared_ptr<ClState> FindClState(void* cl) noexcept;

enum WriteKind : int {
    kWkNone = 0,
    kWkCopyBufferRegion = 1,
    kWkCopyResource = 2,
    kWkCopyTextureRegion = 3,
    kWkClearUavUint = 4,
    kWkClearUavFloat = 5,
    // 6 no se usa (CopyTiles no se hookea; no emitir nombres para el)
    kWkResourceBarrier = 7,
};

// Variantes de root descriptors (vaKind).
enum RootVa : int { kVaCbv = 0, kVaSrv = 1, kVaUav = 2 };

void OnRootSignatureCreated(void* rs, const void* blob, size_t blobLen);
void OnSignatureBlobSerialized(const void* blob, size_t blobLen, const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vdesc);
void OnPsoCreated(void* pso, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, HRESULT hr);
void OnCommandSignatureCreated(void* sig, const D3D12_COMMAND_SIGNATURE_DESC* desc, HRESULT hr);
void OnResourceCreated(ID3D12Resource* res, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE heap);
void OnDescriptorHeapCreated(ID3D12Device* dev, ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC* desc);
void OnSrvCreated(ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest, bool hasDesc);
void OnUavCreated(ID3D12Resource* res, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest, bool hasDesc);

void OnCmdReset(void* cl, void* pso);
void OnCmdClearState(void* cl, void* pso);
void OnCmdClose(void* cl);
// Hotfix v0.10.5: marca la CL como usuaria de Enhanced Barriers (TopologyCache
// fail-safe a FAST dinamico; paridad Rust on_cl_enhanced_barrier).
void OnClEnhancedBarrier(void* cl) noexcept;
void OnCmdDestroyed(void* cl) noexcept;
// Hotfix v0.10.8 (paridad Rust track::clear_all_cl_topo_accounting): limpia el
// registro de usos/creaciones de TopologyCache de todas las CL (on_device_destroyed).
void ClearAllClTopoAccounting() noexcept;
void OnCmdSetPso(void* cl, void* pso);
void OnCmdSetRootSignature(void* cl, bool graphics, void* rs);
void OnCmdRootTable(void* cl, bool graphics, UINT rootParam, uint64_t gpuHandle);
void OnCmdRootConst1(void* cl, bool graphics, UINT rootParam, UINT value, UINT offset);
void OnCmdRootConstN(void* cl, bool graphics, UINT rootParam, UINT num, const void* data, UINT offset);
void OnCmdRootVa(void* cl, bool graphics, int vaKind, UINT rootParam, uint64_t va);
void OnCmdTopology(void* cl, D3D12_PRIMITIVE_TOPOLOGY topo);
void OnCmdIndexBuffer(void* cl, const D3D12_INDEX_BUFFER_VIEW* view);
void OnCmdVertexBuffers(void* cl, UINT startSlot, UINT num, const D3D12_VERTEX_BUFFER_VIEW* views);
void OnCmdWrite(void* cl, ID3D12Resource* dst, int writeKind);
void OnCmdDispatchMesh(void* cl, UINT x, UINT y, UINT z, bool emulated,
                       const char* skipReason = nullptr);
void OnCmdExecuteIndirect(void* cl, void* sig, UINT maxCount, ID3D12Resource* args, UINT64 argsOff,
                          ID3D12Resource* count, UINT64 countOff, bool emulated = true,
                          const char* skipReason = nullptr);

}  // namespace track
}  // namespace mh
