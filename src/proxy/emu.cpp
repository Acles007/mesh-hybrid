#include "emu.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "emu_logic.h"
#include "log.h"
#include "mesh_registry.h"
#include "ms_meta.h"
#include "pso_cache.h"
#include "pso_cache_identity.h"
#include "registry_loader.h"
#include "sha256.h"
#include "stream.h"
#include "track.h"

#ifdef MESH_HYBRID_WITH_DXIL
#include "dxil_converter.h"
#endif

namespace mh::emu {
namespace {

// RAII COM minimo (C4): adopta o toma referencia y libera en destructor.
template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ComPtr& operator=(ComPtr&& o) noexcept {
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

// R1: estado process-lifetime en heap con puntero crudo que NO se destruye al
// descargar el modulo. Evita llamar a Release() sobre PSOs/RS/recursos/dispositivo
// D3D12 desde destructores estaticos durante DLL_PROCESS_DETACH / teardown CRT
// (amdxc64: 0xC0000409). Los objetos se retienen durante toda la vida del proceso.
template <typename T>
T* LeakedState() {
    static T* state = new T();
    return state;
}

// ---------------------------------------------------------------------------
// Directorios / entorno
// ---------------------------------------------------------------------------
std::mutex g_pathMu;
std::wstring g_proxyDir, g_exeDir, g_logDir, g_cacheRoot, g_failedDir;

void EnsureDirRecursive(const std::wstring& path) noexcept {
    if (path.empty()) return;
    try {
        for (size_t i = 0; i < path.size(); ++i) {
            const wchar_t c = path[i];
            if (c != L'\\' && c != L'/') continue;
            if (i == 0) continue;
            if (i == 2 && path[1] == L':') continue;  // "C:\"
            const std::wstring part = path.substr(0, i);
            if (part.empty()) continue;
            CreateDirectoryW(part.c_str(), nullptr);
        }
        CreateDirectoryW(path.c_str(), nullptr);
    } catch (...) {
    }
}

std::wstring FormatHash64Hex(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%016llx", static_cast<unsigned long long>(v));
    return std::wstring(b, b + std::strlen(b));
}

// ---------------------------------------------------------------------------
// Feature support / caps
// ---------------------------------------------------------------------------
std::atomic<bool> g_spoof122{false};
std::mutex g_capsMu;
std::unordered_map<void*, bool> g_native16;

// ---------------------------------------------------------------------------
// Root signatures
// ---------------------------------------------------------------------------
struct RsEmuInfo {
    mutable std::mutex mu;  // protege la construccion perezosa de variantes
    uint64_t originalHash64 = 0;
    std::string originalHashHex;
    uint32_t numParams = 0;
    uint32_t nodeMask = 0;
    int emuUav = -1;
    int emuSrv = -1;
    int emuArgs = -1;
    int emuOff = -1;
    bool mesh = false;           // root sig con visibilidad MESH/AMP reescrita
    bool variantsBuilt = false;  // gfxVariantRs + computeRs + params listos
    std::vector<uint8_t> originalBlob;  // para construir variantes perezosas (sample ALL)
    std::vector<RsParamLayout> params;
    ComPtr<ID3D12RootSignature> gfxVariantRs;  // variante gfx (propia o game rs reescrita)
    ComPtr<ID3D12RootSignature> computeRs;     // variante compute (propia)
};

struct RsState {
    std::shared_mutex mu;
    std::unordered_map<void*, std::shared_ptr<RsEmuInfo>> map;
};
RsState& RsS() { return *LeakedState<RsState>(); }

std::shared_mutex g_apiMu;
PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE g_serializeVRS = nullptr;
PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER g_createDeser = nullptr;

constexpr UINT kEmuSpace = 999;
constexpr UINT kEmuOffDwords = 3;
constexpr UINT kPlaceholderSpace = 10000;

UINT RootCost(const D3D12_ROOT_PARAMETER1& p) {
    switch (p.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: return 1;
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: return p.Constants.Num32BitValues;
    default: return 2;
    }
}

D3D12_SHADER_VISIBILITY RemapVis(D3D12_SHADER_VISIBILITY v, bool& changed) {
    if (v == D3D12_SHADER_VISIBILITY_MESH) {
        changed = true;
        return D3D12_SHADER_VISIBILITY_VERTEX;
    }
    if (v == D3D12_SHADER_VISIBILITY_AMPLIFICATION) {
        changed = true;
        return D3D12_SHADER_VISIBILITY_HULL;
    }
    return v;
}

bool SerializeDesc1(PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize, const D3D12_ROOT_SIGNATURE_DESC1& d,
                    std::vector<uint8_t>& outBlob, std::string* err) {
    if (!serialize) {
        if (err) *err = "serialize api nula";
        return false;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = d;
    ID3DBlob* blob = nullptr;
    ID3DBlob* eblob = nullptr;
    const HRESULT hr = serialize(&vd, &blob, &eblob);
    if (FAILED(hr) || !blob) {
        if (err) {
            char b[96];
            std::snprintf(b, sizeof b, "D3D12SerializeVersionedRootSignature hr=0x%08x", static_cast<unsigned>(hr));
            *err = b;
            if (eblob && eblob->GetBufferPointer()) {
                *err += " ";
                *err += static_cast<const char*>(eblob->GetBufferPointer());
            }
        }
        if (eblob) eblob->Release();
        if (blob) blob->Release();
        return false;
    }
    if (eblob) eblob->Release();
    const uint8_t* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
    const size_t n = blob->GetBufferSize();
    outBlob.assign(p, p + n);
    blob->Release();
    return true;
}

// ---------------------------------------------------------------------------
// Emulated PSOs
// ---------------------------------------------------------------------------
struct VariantInfo {
    bool available = false;
    ComPtr<ID3D12PipelineState> cs;
    ComPtr<ID3D12PipelineState> gfx;
    uint32_t maxVerts = 0;
    uint32_t maxPrims = 0;
    uint32_t maxGroups = 0;
    uint32_t idxRegion = 0;
    uint32_t vertexBytes = 0;
    // Hito 5B (ABI 11): tamano del indice de SALIDA en scratch (2=R16, 4=R32)
    // y flags de layout FAST (compacted/R16). El FALLBACK siempre es 4/false.
    uint16_t indexSize = 4;
    bool compacted = false;
    bool indexR16 = false;
};

struct EmuPso {
    uint64_t layoutHash = 0;
    uint64_t meshGroupId = 0;
    uint64_t msHash64 = 0;
    uint64_t psHash64 = 0;
    uint64_t asHash64 = 0;
    uint64_t rootSigHash64 = 0;
    std::string msHashHex;
    std::string psHashHex;
    std::string asHashHex;
    std::string rootSigHashHex;
    std::string layoutHashHex;
    bool hasEntry = false;
    uint32_t entryFlags = 0;
    registry::MregClassification classification = registry::MregClassification::UNKNOWN;
    bool useFastPath = false;
    bool rejected = false;
    uint16_t entryIndexSize = 0;  // M8 (0 si sin entrada)
    uint16_t entryUviSize = 0;
    VariantInfo fast;
    VariantInfo fallback;
    std::shared_ptr<RsEmuInfo> rsInfo;  // mantiene vivas las RS variantes
    ID3D12RootSignature* gameRs = nullptr;  // RS original del juego (game-owned)
    ID3D12RootSignature* gfxRs = nullptr;   // variante gfx usada por la emulacion
    ID3D12RootSignature* computeRs = nullptr;
    int emuUav = -1;
    int emuSrv = -1;
    int emuArgs = -1;
    int emuOff = -1;
    std::string buildNote;
};

// C4/R1: ownership retenida en estado heap process-lifetime (sin destructor
// estatico). g_psoOwnership conserva los PSOs emulados (y RS variantes) para
// que una command list ya grabada nunca use un PSO liberado; al salir el
// proceso no se llama Release desde estaticos (evita crash de driver teardown).
// Hito 5A: generacion del mapa EmuPso; se incrementa en RegisterEmuPso para
// invalidar caches por ClState que referencian un EmuPso.
std::atomic<uint64_t> g_emuPsoGen{0};

struct PsoState {
    std::shared_mutex mu;
    std::unordered_map<void*, std::shared_ptr<EmuPso>> map;
    std::mutex ownMu;
    std::vector<std::shared_ptr<EmuPso>> ownership;
};
PsoState& PsoS() { return *LeakedState<PsoState>(); }

void RetainEmuPso(const std::shared_ptr<EmuPso>& pso) {
    if (!pso) return;
    PsoState& st = PsoS();
    std::lock_guard<std::mutex> lk(st.ownMu);
    st.ownership.push_back(pso);
}

std::shared_ptr<EmuPso> FindEmuPso(void* pso) {
    if (!pso) return nullptr;
    PsoState& st = PsoS();
    std::shared_lock<std::shared_mutex> lk(st.mu);
    auto it = st.map.find(pso);
    return it == st.map.end() ? nullptr : it->second;
}

void RegisterEmuPso(void* key, const std::shared_ptr<EmuPso>& pso) {
    if (!key || !pso) return;
    PsoState& st = PsoS();
    std::unique_lock<std::shared_mutex> lk(st.mu);
    if (!st.map.count(key) && st.map.size() >= 65536) st.map.erase(st.map.begin());
    st.map[key] = pso;
    g_emuPsoGen.fetch_add(1, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Dispatch key -> MeshGroupID O(1)
// ---------------------------------------------------------------------------
struct DispatchGroupEntry {
    uint64_t meshGroupId = 0;
    uint64_t layoutHash = 0;
};

struct KeyState {
    std::shared_mutex mu;
    std::unordered_map<uint64_t, DispatchGroupEntry> map;
};
KeyState& KeyS() { return *LeakedState<KeyState>(); }

// ---------------------------------------------------------------------------
// Device resources perezosos (scratch 256 MiB + draw args 64 KiB + trash + upload ring)
// Hito 5B (ABI 11): layout de scratch ampliado; mismas constantes que
// mh::dxil::kScratchCap/kDrawArgsOffset/kTrashOffset (contrato del conversor).
// ---------------------------------------------------------------------------
constexpr uint32_t kScratchCap = 256u << 20;
constexpr uint32_t kDrawArgsRegionBytes = 64u * 1024u;
constexpr uint32_t kIndirectDrawArgStride = 20u;
constexpr uint32_t kIndirectCountReserveBytes = 256u;
constexpr uint32_t kMaxFastGroups =
    (kDrawArgsRegionBytes - kIndirectCountReserveBytes) / kIndirectDrawArgStride;  // 3264
constexpr uint32_t kDrawArgsOffset = kScratchCap;
constexpr uint32_t kIndirectCountOffset = kDrawArgsOffset + kDrawArgsRegionBytes - 16u;
constexpr uint32_t kTrashOffset = kScratchCap + kDrawArgsRegionBytes;
constexpr UINT64 kScratchTrash = 1ull << 20;
constexpr UINT64 kScratchTotal = static_cast<UINT64>(kScratchCap) + kDrawArgsRegionBytes + kScratchTrash + 4096ull;
constexpr UINT kUploadSlots = 4096;

#ifdef MESH_HYBRID_WITH_DXIL
static_assert(kScratchCap == mh::dxil::kScratchCap, "kScratchCap debe coincidir con dxil");
static_assert(kDrawArgsOffset == mh::dxil::kDrawArgsOffset, "kDrawArgsOffset debe coincidir con dxil");
static_assert(kTrashOffset == mh::dxil::kTrashOffset, "kTrashOffset debe coincidir con dxil");
static_assert(kIndirectCountOffset == mh::dxil::kIndirectCountOffset, "kIndirectCountOffset debe coincidir con dxil");
static_assert(kMaxFastGroups == mh::dxil::kMaxFastGroups, "kMaxFastGroups debe coincidir con dxil");
#endif

struct EmuDevice {
    // Clave canonica del dispositivo: mismo void* que indexa DevState::map
    // (ID3D12Device*). ClState::emuDevice guarda esta clave, NO this, para que
    // FindEmuDevice() encuentre siempre el EmuDevice correcto.
    void* key = nullptr;
    std::mutex mu;  // inicializacion perezosa
    bool tried = false;
    bool ok = false;
    ComPtr<ID3D12Device> dev;  // AddRef propio, Release en destructor
    ComPtr<ID3D12Resource> scratch;
    D3D12_GPU_VIRTUAL_ADDRESS scratchVA = 0;
    ComPtr<ID3D12Resource> upload;
    D3D12_GPU_VIRTUAL_ADDRESS uploadVA = 0;
    UINT* uploadPtr = nullptr;
    ComPtr<ID3D12Fence> fence;
    // Hito 5B: firmas internas {DISPATCH} stride 12 y {DRAW_INDEXED} stride 20.
    ComPtr<ID3D12CommandSignature> dispatchSig;
    ComPtr<ID3D12CommandSignature> drawIndexedSig;
    // M1 (auditoria): 64 B en upload heap con ceros para resetear GPU-side el
    // contador kIndirectCountOffset antes de cada CS compacted indirecto.
    ComPtr<ID3D12Resource> zeroBlob;

    // C3/R5: estado fisico del scratch a nivel de DISPOSITIVO (no por command
    // list) y serializacion de la grabacion de DispatchMesh emulado.
    // scratchState = estado tras la ultima grabacion; committedScratchState =
    // estado tras la ultima CL emulada realmente enviada a la cola. Si una CL
    // grabada se resetea sin Execute se restaura scratchState al confirmado.
    std::mutex recordMu;
    D3D12_RESOURCE_STATES scratchState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES committedScratchState = D3D12_RESOURCE_STATE_COMMON;

    // M1: ring de dims con slots pendientes de fence (0/libre o fence value).
    // Hito 4: slotReservaId guarda el token (ownerGen) de la ultima reserva
    // del slot; reservaIdNext es monotono.
    std::mutex uploadMu;
    std::vector<uint64_t> slotPending;    // kUploadSlots entradas
    std::vector<uint64_t> slotReservaId;  // kUploadSlots entradas (0 = nadie)
    uint64_t reservaIdNext = 0;
    uint32_t cursor = 0;
    uint64_t fenceNext = 0;
    // R2: serializa ExecuteCommandLists original + Signal para que el valor
    // monotonico de la fence respete el orden real de ejecucion en la cola.
    std::mutex submitMu;
    std::atomic<void*> firstQueue{nullptr};
    std::atomic<bool> multiQueueWarned{false};
    std::atomic<bool> multiQueueDisabled{false};  // R5: multi-cola => skip emulacion

    ~EmuDevice() {
        if (upload && uploadPtr) upload->Unmap(0, nullptr);
        uploadPtr = nullptr;
    }
};

struct DevState {
    std::mutex mu;
    std::unordered_map<void*, std::shared_ptr<EmuDevice>> map;
};
DevState& DevS() { return *LeakedState<DevState>(); }

constexpr D3D12_RESOURCE_STATES kScratchRead = D3D12_RESOURCE_STATE_INDEX_BUFFER |
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                               D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
                                               D3D12_RESOURCE_STATE_COPY_SOURCE;

struct LogThrottle {
    std::atomic<uint32_t> n{0};
    bool Allow(uint32_t limit = 8) {
        const uint32_t v = n.fetch_add(1, std::memory_order_relaxed);
        return v < limit || (v % 1024u) == 0u;
    }
};

LogThrottle g_skipNoPsoLog;
LogThrottle g_skipNotReadyLog;
LogThrottle g_skipRsMismatchLog;
LogThrottle g_skipNoVariantLog;
LogThrottle g_skipDeviceLog;
LogThrottle g_drawCountOverflowLog;
LogThrottle g_indirectSkipLog;
LogThrottle g_uploadFullLog;
LogThrottle g_indexEvidenceLog;
LogThrottle g_indexMismatchLog;
LogThrottle g_multiQueueLog;
LogThrottle g_resyncLog;
LogThrottle g_needsLower16MismatchLog;
LogThrottle g_dispatchVariantLog;
LogThrottle g_indirectEmuLog;

static void WarnMultiQueueOnce(EmuDevice& d) {
    if (!d.multiQueueWarned.exchange(true) && g_multiQueueLog.Allow()) {
        mh::DiagLog("warn",
                    "emu: mas de una cola/ExecuteCommandLists distinta usa emulacion; se deshabilita DispatchMesh "
                    "emulado (skip fail-safe para no emitir transiciones scratch incorrectas)");
    }
}

std::atomic<uint64_t> g_emulatedDispatches{0};
std::atomic<uint64_t> g_skippedDispatches{0};
std::atomic<uint64_t> g_emulatedIndirect{0};
std::atomic<uint64_t> g_skippedIndirect{0};

// ---------------------------------------------------------------------------
// Diagnostico / logs failed
// ---------------------------------------------------------------------------
void Diag(const char* level, const std::string& msg) { mh::DiagLog(level, msg); }

void QueueFailure(const std::string& msHex, const std::string& psHex, const std::string& asHex, int32_t hr,
                  const char* source, const std::string& layoutHex, const std::string& rootHex, uint32_t flags,
                  bool hasFlags, uint64_t mgid, bool hasMgid, const std::string& reason,
                  bool useContractName = true) noexcept {
    try {
        char hrb[24];
        std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
        std::string msg = std::string("emu: ") + (source ? source : "failure") + " hr=" + hrb;
        if (!reason.empty()) msg += " reason=" + reason;
        if (!layoutHex.empty()) msg += " layout_hash=" + layoutHex;
        if (hasMgid) msg += " mesh_group_id=" + std::to_string(mgid);
        Diag("warn", msg);
        mh::PsoFailureContext ctx;
        ctx.layoutHash = layoutHex;
        ctx.rootSigHash = rootHex;
        ctx.flags = flags;
        ctx.hasFlags = hasFlags;
        ctx.reason = reason.empty() ? std::string(source ? source : "failure") : reason;
        ctx.meshGroupId = mgid;
        ctx.hasMeshGroupId = hasMgid;
        ctx.contractName = useContractName && !msHex.empty();
        mh::QueuePsoFailure(msHex, psHex, asHex, hr, source ? source : "CreatePipelineState", &ctx);
    } catch (...) {
    }
}

void DumpFailed(const std::string& hashHex, const char* stage, const void* data, size_t len) noexcept {
    try {
        if (!hashHex.empty() && data && len) mh::QueueFailedShaderDump(hashHex, stage, data, len);
    } catch (...) {
    }
}

std::string Hex64(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%016llx", static_cast<unsigned long long>(v));
    return std::string(b);
}

// ---------------------------------------------------------------------------
// Command list ops helpers
// ---------------------------------------------------------------------------
void BindRootArgsImpl(ID3D12GraphicsCommandList* cl, const EmuClOps& ops, const track::BindState& b, bool graphics) {
    for (UINT i = 0; i < b.args.size(); ++i) {
        const track::RootArg& a = b.args[i];
        switch (a.kind) {
        case track::RootArg::Table:
            if (graphics)
                ops.setGraphicsRootDescriptorTable(cl, i, D3D12_GPU_DESCRIPTOR_HANDLE{a.value});
            else
                ops.setComputeRootDescriptorTable(cl, i, D3D12_GPU_DESCRIPTOR_HANDLE{a.value});
            break;
        case track::RootArg::Consts:
            if (!a.consts.empty() && a.consts.size() <= 64) {
                if (graphics)
                    ops.setGraphicsRoot32BitConstants(cl, i, static_cast<UINT>(a.consts.size()), a.consts.data(), 0);
                else
                    ops.setComputeRoot32BitConstants(cl, i, static_cast<UINT>(a.consts.size()), a.consts.data(), 0);
            }
            break;
        case track::RootArg::Cbv:
            if (graphics)
                ops.setGraphicsRootConstantBufferView(cl, i, a.value);
            else
                ops.setComputeRootConstantBufferView(cl, i, a.value);
            break;
        case track::RootArg::Srv:
            if (graphics)
                ops.setGraphicsRootShaderResourceView(cl, i, a.value);
            else
                ops.setComputeRootShaderResourceView(cl, i, a.value);
            break;
        case track::RootArg::Uav:
            if (graphics)
                ops.setGraphicsRootUnorderedAccessView(cl, i, a.value);
            else
                ops.setComputeRootUnorderedAccessView(cl, i, a.value);
            break;
        default: break;
        }
    }
}

D3D12_RESOURCE_BARRIER MakeTransition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

D3D12_RESOURCE_BARRIER MakeUavBarrier(ID3D12Resource* r) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    return b;
}

// ---------------------------------------------------------------------------
// Stream builder
// ---------------------------------------------------------------------------
template <typename T>
void AppendSubobj(std::vector<char>& buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t, const T& v) {
    const size_t sz = SubObjSizeOf<T>();
    const size_t base = buf.size();
    buf.resize(base + sz, 0);
    SubObj<T> s{};
    s.type = t;
    s.inner = v;
    const size_t copy = sizeof(s) < sz ? sizeof(s) : sz;
    std::memcpy(buf.data() + base, &s, copy);
}

void AppendRaw(std::vector<char>& buf, const char* p, size_t n) {
    if (p && n) buf.insert(buf.end(), p, p + n);
}

D3D12_PIPELINE_STATE_STREAM_DESC MakeStreamDesc(std::vector<char>& buf, size_t size) {
    D3D12_PIPELINE_STATE_STREAM_DESC d{};
    d.SizeInBytes = size;
    d.pPipelineStateSubobjectStream = buf.empty() ? nullptr : buf.data();
    return d;
}

// ---------------------------------------------------------------------------
// Native 18 lowering del PS (si el dispositivo no soporta ops nativas 16-bit)
// ---------------------------------------------------------------------------
void LowerPsIfNeeded(ID3D12Device* dev, const D3D12_SHADER_BYTECODE* ps, std::vector<uint8_t>& outUsed,
                     bool& lowered) {
    lowered = false;
    outUsed.clear();
    if (!ps || !ps->pShaderBytecode || !ps->BytecodeLength) return;
    const uint8_t* p = static_cast<const uint8_t*>(ps->pShaderBytecode);
    outUsed.assign(p, p + ps->BytecodeLength);
    if (!ShaderNeedsNative16(p, ps->BytecodeLength)) return;
    if (GetDeviceNative16(dev)) return;
#ifdef MESH_HYBRID_WITH_DXIL
    int32_t hr = 0;
    std::string err;
    const std::vector<uint8_t> low = mh::dxil::Lower16Bytecode(outUsed, &hr, &err);
    if (!low.empty() && SUCCEEDED(static_cast<HRESULT>(hr))) {
        outUsed = low;
        lowered = true;
        Diag("info", "emu: PS lower16 aplicado tamano=" + std::to_string(outUsed.size()));
    } else {
        char hrb[24];
        std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
        Diag("warn", std::string("emu: Lower16Bytecode(PS) fallo hr=") + hrb + " " + err);
    }
#else
    (void)dev;
#endif
}

// ---------------------------------------------------------------------------
// Registro de comandos / signatures mesh
// ---------------------------------------------------------------------------
struct MeshSigInfo {
    uint32_t stride = 0;
    bool simple = false;
};
std::shared_mutex g_sigMu;
std::unordered_map<const void*, MeshSigInfo> g_meshSigs;

#ifdef MESH_HYBRID_WITH_DXIL
// ---------------------------------------------------------------------------
// Hito 5B: cache/pso_cache.bin (CachedPSO) en la creacion de PSOs emulados.
// Estado perezoso process-lifetime por ID3D12Device* (LeakedState, sin
// destructores estaticos que hagan Release D3D12). Las entries se cargan una
// sola vez por dispositivo y nunca se modifican despues; LookupCachedPso
// devuelve un puntero estable al blob (valido toda la vida del proceso) y el
// llamador solo debe usarlo durante la llamada a Create*PipelineState.
// ---------------------------------------------------------------------------
LogThrottle g_psoCacheMissLog;

bool PsoCacheEnvFlag(const wchar_t* name) noexcept {
    wchar_t v[64];
    const DWORD n = GetEnvironmentVariableW(name, v, static_cast<DWORD>(sizeof(v) / sizeof(v[0]) - 1));
    if (n == 0 || n >= sizeof(v) / sizeof(v[0]) - 1) return false;
    v[n] = L'\0';
    return v[0] != L'\0' && !(v[0] == L'0' && v[1] == L'\0');
}

bool PsoCacheEnvPath(std::wstring& out) {
    out.clear();
    wchar_t buf[4096];
    const DWORD n = GetEnvironmentVariableW(L"MESH_HYBRID_PSO_CACHE", buf,
                                            static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return false;
    out.assign(buf, n);
    return !out.empty();
}

std::wstring ResolvePsoCachePath() {
    std::wstring envPath;
    if (PsoCacheEnvPath(envPath)) return envPath;
    std::wstring cacheRoot;
    {
        std::lock_guard<std::mutex> lk(g_pathMu);
        cacheRoot = g_cacheRoot;
    }
    if (cacheRoot.empty()) return L"pso_cache.bin";
    return mh::pso_cache::DefaultPsoCachePath(cacheRoot);
}

std::string PsoCachePathUtf8(const std::wstring& s) {
    if (s.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr,
                                      nullptr);
    if (n <= 0) return std::string();
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

const char* PsoStageName(mh::pso_cache::PsoStage stage) noexcept {
    switch (stage) {
    case mh::pso_cache::PsoStage::CsFast: return "cs_fast";
    case mh::pso_cache::PsoStage::CsFallback: return "cs_fallback";
    case mh::pso_cache::PsoStage::GfxFast: return "gfx_fast";
    case mh::pso_cache::PsoStage::GfxFallback: return "gfx_fallback";
    }
    return "unknown";
}

struct PsoCacheKey {
    uint64_t layoutHash = 0;
    uint32_t bundleCrc32 = 0;
    uint32_t stage = 0;
    uint64_t auxHash = 0;
    bool operator==(const PsoCacheKey& o) const noexcept {
        return layoutHash == o.layoutHash && bundleCrc32 == o.bundleCrc32 && stage == o.stage &&
               auxHash == o.auxHash;
    }
};

struct PsoCacheKeyHash {
    size_t operator()(const PsoCacheKey& k) const noexcept {
        uint64_t h = registry::Mix64(k.layoutHash ^ (static_cast<uint64_t>(k.bundleCrc32) << 32));
        h = registry::Mix64(h ^ (static_cast<uint64_t>(k.stage) * 0x9E3779B97F4A7C15ull));
        h = registry::Mix64(h ^ k.auxHash);
        return static_cast<size_t>(h);
    }
};

struct PsoCacheDeviceState {
    std::mutex mu;
    bool tried = false;
    bool enabled = false;
    std::wstring path;
    uint64_t adapterLuid = 0;
    uint64_t driverVersion = 0;
    std::vector<mh::pso_cache::PsoCacheEntry> entries;
    std::unordered_map<PsoCacheKey, const std::vector<uint8_t>*, PsoCacheKeyHash> blobs;
};

struct PsoCacheGlobalState {
    std::mutex mu;
    std::unordered_map<void*, PsoCacheDeviceState*> devices;
};
PsoCacheGlobalState& PsoCacheS() { return *LeakedState<PsoCacheGlobalState>(); }

PsoCacheDeviceState* GetPsoCacheDeviceState(ID3D12Device* dev) noexcept {
    if (!dev) return nullptr;
    try {
        PsoCacheGlobalState& st = PsoCacheS();
        std::lock_guard<std::mutex> lk(st.mu);
        auto it = st.devices.find(static_cast<void*>(dev));
        if (it != st.devices.end()) return it->second;
        auto* e = new PsoCacheDeviceState();
        st.devices.emplace(static_cast<void*>(dev), e);
        return e;
    } catch (...) {
        return nullptr;
    }
}

// Requiere st.mu tomado. Resuelve ruta + identidad y carga el fichero una vez;
// cualquier fallo deja la cache deshabilitada (fail-safe, nunca fatal).
void InitPsoCacheLocked(ID3D12Device* dev, PsoCacheDeviceState& st) {
    if (st.tried) return;
    st.tried = true;
    if (PsoCacheEnvFlag(L"MESH_HYBRID_NO_PSO_CACHE")) {
        Diag("info", "emu: pso_cache deshabilitado por MESH_HYBRID_NO_PSO_CACHE");
        return;
    }
    st.path = ResolvePsoCachePath();
    const std::string pathUtf8 = PsoCachePathUtf8(st.path);
    uint64_t luid = 0;
    uint64_t dv = 0;
    std::string ierr;
    if (!mh::pso_cache::QueryPsoCacheIdentity(dev, luid, dv, &ierr)) {
        Diag("info", "emu: pso_cache deshabilitado (identidad adapter/driver no disponible" +
                         (ierr.empty() ? std::string() : ": " + ierr) + ")");
        return;
    }
    st.adapterLuid = luid;
    st.driverVersion = dv;
    uint64_t fileLuid = 0;
    uint64_t fileDv = 0;
    std::vector<mh::pso_cache::PsoCacheEntry> loaded;
    std::string lerr;
    if (!mh::pso_cache::LoadPsoCache(st.path, fileLuid, fileDv, loaded, &lerr)) {
        if (lerr == "open failed") {
            Diag("info", "emu: pso_cache no encontrado path=" + pathUtf8 + " (sin cache)");
        } else {
            Diag("info", "emu: pso_cache no cargado path=" + pathUtf8 + " err=" + lerr + " (sin cache)");
        }
        return;
    }
    if (fileLuid != luid || fileDv != dv) {
        Diag("info", "emu: pso_cache ignorado (identidad adapter/driver distinta)");
        return;
    }
    st.entries = std::move(loaded);
    st.blobs.reserve(st.entries.size() * 2u + 1u);
    for (const mh::pso_cache::PsoCacheEntry& e : st.entries) {
        PsoCacheKey k{e.layout_hash, e.bundle_crc32, e.stage, e.aux_hash};
        st.blobs.emplace(k, &e.blob);
    }
    st.enabled = true;
    Diag("info", "emu: pso_cache cargado path=" + pathUtf8 +
                     " entries=" + std::to_string(st.entries.size()) + " adapter=" + Hex64(luid) +
                     " driver=" + Hex64(dv));
}

const std::vector<uint8_t>* LookupCachedPso(ID3D12Device* dev, uint64_t layoutHash, uint32_t bundleCrc32,
                                            mh::pso_cache::PsoStage stage, uint64_t auxHash) noexcept {
    try {
        if (!dev || bundleCrc32 == 0u) return nullptr;
        if (!mh::pso_cache::IsValidStage(static_cast<uint32_t>(stage))) return nullptr;
        PsoCacheDeviceState* st = GetPsoCacheDeviceState(dev);
        if (!st) return nullptr;
        std::lock_guard<std::mutex> lk(st->mu);
        if (!st->tried) InitPsoCacheLocked(dev, *st);
        if (!st->enabled) return nullptr;
        const PsoCacheKey k{layoutHash, bundleCrc32, static_cast<uint32_t>(stage), auxHash};
        auto it = st->blobs.find(k);
        if (it == st->blobs.end() || !it->second || it->second->empty()) return nullptr;
        // Puntero estable: st->entries y sus blobs no se modifican tras el init.
        return it->second;
    } catch (...) {
        return nullptr;
    }
}

// ---------------------------------------------------------------------------
// Construccion de PSOs emulados
// ---------------------------------------------------------------------------
struct EmuBuildInputs {
    ID3D12Device2* dev = nullptr;
    const D3D12_SHADER_BYTECODE* ms = nullptr;
    const D3D12_SHADER_BYTECODE* ps = nullptr;
    const D3D12_SHADER_BYTECODE* as = nullptr;
    ID3D12RootSignature* rs = nullptr;
    std::vector<char> baseStream;
    EmuDeviceOps ops;
};

ID3D12PipelineState* CreateCsPso(ID3D12Device* dev, ID3D12RootSignature* rs, const std::vector<uint8_t>& cs,
                                 HRESULT& hr, const EmuDeviceOps& ops, uint64_t layoutHash = 0,
                                 uint32_t bundleCrc32 = 0,
                                 mh::pso_cache::PsoStage stage = mh::pso_cache::PsoStage::CsFast,
                                 uint64_t auxHash = 0) {
    if (!dev || !rs || cs.empty() || !ops.createComputePso) {
        hr = E_INVALIDARG;
        return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = rs;
    cd.CS.pShaderBytecode = cs.data();
    cd.CS.BytecodeLength = cs.size();
    const std::vector<uint8_t>* cached = LookupCachedPso(dev, layoutHash, bundleCrc32, stage, auxHash);
    if (!cached) {
        if (g_psoCacheMissLog.Allow(64)) {
            Diag("info", "emu: pso_cache miss stage=" + std::string(PsoStageName(stage)) +
                             " layout=" + Hex64(layoutHash));
        }
    } else {
        cd.CachedPSO.pCachedBlob = cached->data();
        cd.CachedPSO.CachedBlobSizeInBytes = cached->size();
        ID3D12PipelineState* psoCached = nullptr;
        hr = ops.createComputePso(dev, &cd, IID_PPV_ARGS(&psoCached));
        if (SUCCEEDED(hr) && psoCached) {
            Diag("info", "emu: pso_cache hit stage=" + std::string(PsoStageName(stage)) +
                             " layout=" + Hex64(layoutHash) + " bytes=" + std::to_string(cached->size()));
            return psoCached;
        }
        if (psoCached) psoCached->Release();
        char hrb[24];
        std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(hr));
        Diag("warn", "emu: pso_cache rechazado stage=" + std::string(PsoStageName(stage)) + " hr=" + hrb +
                         "; reintento sin CachedPSO");
        cd.CachedPSO = D3D12_CACHED_PIPELINE_STATE{};
    }
    ID3D12PipelineState* pso = nullptr;
    hr = ops.createComputePso(dev, &cd, IID_PPV_ARGS(&pso));
    if (FAILED(hr) || !pso) {
        if (pso) pso->Release();
        return nullptr;
    }
    return pso;
}

ID3D12PipelineState* CreateGfxPso(ID3D12Device2* dev, const std::vector<char>& baseStream,
                                  const std::vector<uint8_t>& psBytes, const std::vector<uint8_t>& vsBytes,
                                  HRESULT& hr, const EmuDeviceOps& ops) {
    if (!dev || !ops.createGfxPso || vsBytes.empty()) {
        hr = E_INVALIDARG;
        return nullptr;
    }
    // Nota Hito 5B: el warmer solo persiste blobs CachedPSO de PSOs compute; el
    // stream gfx del warmer (sintetico) no coincide con los subobjetos reales
    // del juego/proxy (DSV_FORMAT/DEPTH_STENCIL1/FLAGS/etc.) y el driver
    // rechazaba gfx_fast/gfx_fallback con 0x80070057. Por eso gfx no usa
    // CachedPSO (se crea siempre el stream real sin subobjeto CACHED_PSO).
    std::vector<char> buf = baseStream;
    if (!psBytes.empty()) {
        D3D12_SHADER_BYTECODE ps{};
        ps.pShaderBytecode = psBytes.data();
        ps.BytecodeLength = psBytes.size();
        AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, ps);
    }
    D3D12_SHADER_BYTECODE vs{};
    vs.pShaderBytecode = vsBytes.data();
    vs.BytecodeLength = vsBytes.size();
    AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vs);
    AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                 D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    const D3D12_PIPELINE_STATE_STREAM_DESC d = MakeStreamDesc(buf, buf.size());
    ID3D12PipelineState* pso = nullptr;
    hr = ops.createGfxPso(dev, &d, IID_PPV_ARGS(&pso));
    if (FAILED(hr) || !pso) {
        if (pso) pso->Release();
        return nullptr;
    }
    return pso;
}
#endif  // MESH_HYBRID_WITH_DXIL

}  // namespace

// ===========================================================================
// API publica
// ===========================================================================
void Init(const std::wstring& proxyDir, const std::wstring& exeDir, const std::wstring& logDir) noexcept {
    try {
        std::lock_guard<std::mutex> lk(g_pathMu);
        g_proxyDir = proxyDir;
        g_exeDir = exeDir;
        g_logDir = logDir;
        // cache_root: MESH_HYBRID_CACHE_DIR -> <proxyDir>\cache\translated ->
        // <exeDir>\cache\translated -> cache\translated
        wchar_t buf[32768];
        const DWORD n = GetEnvironmentVariableW(L"MESH_HYBRID_CACHE_DIR", buf,
                                                static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
        if (n > 0 && n < sizeof(buf) / sizeof(buf[0])) {
            g_cacheRoot.assign(buf, n);
        } else if (!proxyDir.empty()) {
            g_cacheRoot = proxyDir + L"\\cache\\translated";
        } else if (!exeDir.empty()) {
            g_cacheRoot = exeDir + L"\\cache\\translated";
        } else {
            g_cacheRoot = L"cache\\translated";
        }
        g_failedDir = logDir.empty() ? L"" : logDir + L"\\failed";
        EnsureDirRecursive(g_cacheRoot);
        if (!g_failedDir.empty()) EnsureDirRecursive(g_failedDir);
    } catch (...) {
    }
}

void SetSpoof122(bool v) noexcept { g_spoof122.store(v, std::memory_order_release); }
bool GetSpoof122() noexcept { return g_spoof122.load(std::memory_order_acquire); }

void SetDeviceNative16(ID3D12Device* dev, bool supported) noexcept {
    if (!dev) return;
    try {
        std::lock_guard<std::mutex> lk(g_capsMu);
        if (!g_native16.count(dev) && g_native16.size() >= 64) g_native16.erase(g_native16.begin());
        g_native16[static_cast<void*>(dev)] = supported;
    } catch (...) {
    }
}

bool GetDeviceNative16(ID3D12Device* dev) noexcept {
    if (!dev) return false;
    try {
        std::lock_guard<std::mutex> lk(g_capsMu);
        auto it = g_native16.find(static_cast<void*>(dev));
        if (it != g_native16.end()) return it->second;
    } catch (...) {
    }
    return false;
}

void SetRootSigApi(PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize,
                   PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createDeserializer) noexcept {
    std::unique_lock<std::shared_mutex> lk(g_apiMu);
    g_serializeVRS = serialize;
    g_createDeser = createDeserializer;
}

static bool BuildRootSignatureVariantsInternal(const void* blob, SIZE_T len, bool requireMeshVisibility,
                                                RootSigRewrite& out) noexcept {
    try {
        out = RootSigRewrite{};
        PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize = nullptr;
        PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createDeser = nullptr;
        {
            std::shared_lock<std::shared_mutex> lk(g_apiMu);
            serialize = g_serializeVRS;
            createDeser = g_createDeser;
        }
        if (!serialize || !createDeser || !blob || len < 16) return false;
        ID3D12VersionedRootSignatureDeserializer* rawDes = nullptr;
        HRESULT hr = createDeser(blob, len, IID_PPV_ARGS(&rawDes));
        ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
        des.Attach(rawDes);
        if (FAILED(hr) || !des) {
            Diag("warn", "emu: root signature deserialize fallo (no se reescribe)");
            return false;
        }
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
        hr = des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd);
        if (FAILED(hr) || !vd) return false;
        const D3D12_ROOT_SIGNATURE_DESC1& d = vd->Desc_1_1;
        if ((d.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) != 0) return false;
        if (d.NumParameters > 64 || (d.NumParameters && !d.pParameters) || d.NumStaticSamplers > 64 ||
            (d.NumStaticSamplers && !d.pStaticSamplers))
            return false;

        std::vector<D3D12_ROOT_PARAMETER1> params(d.pParameters, d.pParameters + d.NumParameters);
        std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(d.pStaticSamplers, d.pStaticSamplers + d.NumStaticSamplers);

        // M5: solo se reescriben en caliente root signatures con visibilidad
        // MESH/AMPLIFICATION real (patron MeshEmu). Las RS mixtas ALL (p.ej. el
        // sample) se dejan intactas y sus variantes se crean perezosamente y
        // aparte cuando un PSO mesh las usa (EnsureRsVariants).
        bool hasMeshVisibility = false;
        for (const D3D12_ROOT_PARAMETER1& p : params) {
            if (p.ShaderVisibility == D3D12_SHADER_VISIBILITY_MESH ||
                p.ShaderVisibility == D3D12_SHADER_VISIBILITY_AMPLIFICATION)
                hasMeshVisibility = true;
        }
        for (const D3D12_STATIC_SAMPLER_DESC& s : samplers) {
            if (s.ShaderVisibility == D3D12_SHADER_VISIBILITY_MESH ||
                s.ShaderVisibility == D3D12_SHADER_VISIBILITY_AMPLIFICATION)
                hasMeshVisibility = true;
        }
        if (requireMeshVisibility && !hasMeshVisibility) return false;

        out.numParams = d.NumParameters;
        out.params.reserve(params.size());
        for (const D3D12_ROOT_PARAMETER1& p : params) {
            RsParamLayout pl;
            pl.type = static_cast<uint32_t>(p.ParameterType);
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                pl.shaderRegister = p.Constants.ShaderRegister;
                pl.space = p.Constants.RegisterSpace;
                pl.numDwords = p.Constants.Num32BitValues;
            } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                if (p.DescriptorTable.NumDescriptorRanges && p.DescriptorTable.pDescriptorRanges) {
                    pl.shaderRegister = p.DescriptorTable.pDescriptorRanges[0].BaseShaderRegister;
                    pl.space = p.DescriptorTable.pDescriptorRanges[0].RegisterSpace;
                }
            } else {
                pl.shaderRegister = p.Descriptor.ShaderRegister;
                pl.space = p.Descriptor.RegisterSpace;
            }
            out.params.push_back(pl);
        }

        // Variante compute: mismos indices; parametros no visibles a compute se
        // sustituyen por placeholders en space 10000+i.
        std::vector<D3D12_ROOT_PARAMETER1> cparams(params);
        std::vector<D3D12_DESCRIPTOR_RANGE1> placeholderRanges(params.size());
        std::vector<D3D12_STATIC_SAMPLER_DESC> csamplers;
        for (size_t i = 0; i < cparams.size(); ++i) {
            D3D12_ROOT_PARAMETER1& p = cparams[i];
            if (p.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL ||
                p.ShaderVisibility == D3D12_SHADER_VISIBILITY_MESH) {
                p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                continue;
            }
            p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            switch (p.ParameterType) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
                D3D12_DESCRIPTOR_RANGE1& r = placeholderRanges[i];
                r = p.DescriptorTable.NumDescriptorRanges ? p.DescriptorTable.pDescriptorRanges[0]
                                                          : D3D12_DESCRIPTOR_RANGE1{};
                r.NumDescriptors = 1;
                r.BaseShaderRegister = 0;
                r.RegisterSpace = kPlaceholderSpace + static_cast<UINT>(i);
                r.OffsetInDescriptorsFromTableStart = 0;
                p.DescriptorTable.NumDescriptorRanges = 1;
                p.DescriptorTable.pDescriptorRanges = &r;
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                p.Constants.ShaderRegister = 0;
                p.Constants.RegisterSpace = kPlaceholderSpace + static_cast<UINT>(i);
                break;
            default:
                p.Descriptor.ShaderRegister = 0;
                p.Descriptor.RegisterSpace = kPlaceholderSpace + static_cast<UINT>(i);
                break;
            }
        }
        for (const D3D12_STATIC_SAMPLER_DESC& s : samplers) {
            if (s.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL ||
                s.ShaderVisibility == D3D12_SHADER_VISIBILITY_MESH) {
                csamplers.push_back(s);
                csamplers.back().ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            }
        }

        bool visChanged = false;
        UINT cost = 0;
        for (D3D12_ROOT_PARAMETER1& p : params) {
            p.ShaderVisibility = RemapVis(p.ShaderVisibility, visChanged);
            cost += RootCost(p);
        }
        for (D3D12_STATIC_SAMPLER_DESC& s : samplers) s.ShaderVisibility = RemapVis(s.ShaderVisibility, visChanged);
        // requireMeshVisibility garantiza hasMeshVisibility; en la ruta perezosa
        // (require=false) no se toca visibilidad si no habia MESH/AMP.
        (void)visChanged;

        if (cost + 3u * 2u + kEmuOffDwords > 64u) {
            Diag("warn", "emu: root signature demasiado grande para params emu (" + std::to_string(cost) + " dwords)");
            return false;
        }
        const D3D12_ROOT_SIGNATURE_FLAGS flags =
            static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(d.Flags & ~(D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                                                                D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS));
        D3D12_ROOT_PARAMETER1 uav{};
        uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        uav.Descriptor = {0, kEmuSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        uav.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        out.emuUav = static_cast<int>(params.size());
        params.push_back(uav);
        cparams.push_back(uav);
        D3D12_ROOT_PARAMETER1 srv = uav;
        srv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        out.emuSrv = static_cast<int>(params.size());
        params.push_back(srv);
        cparams.push_back(srv);
        D3D12_ROOT_PARAMETER1 argsSrv = srv;
        argsSrv.Descriptor.ShaderRegister = 1;
        out.emuArgs = static_cast<int>(params.size());
        params.push_back(argsSrv);
        cparams.push_back(argsSrv);
        D3D12_ROOT_PARAMETER1 off{};
        off.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        off.Constants = {0, kEmuSpace, kEmuOffDwords};
        off.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        out.emuOff = static_cast<int>(params.size());
        params.push_back(off);
        cparams.push_back(off);

        const D3D12_ROOT_SIGNATURE_FLAGS cflags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
            d.Flags & (D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                       D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED));
        D3D12_ROOT_SIGNATURE_DESC1 cd{};
        cd.NumParameters = static_cast<UINT>(cparams.size());
        cd.pParameters = cparams.data();
        cd.NumStaticSamplers = static_cast<UINT>(csamplers.size());
        cd.pStaticSamplers = csamplers.empty() ? nullptr : csamplers.data();
        cd.Flags = cflags;
        std::string cerr;
        if (!SerializeDesc1(serialize, cd, out.computeBlob, &cerr)) {
            out.computeBlob.clear();
            Diag("warn", "emu: root signature compute variant fallo: " + cerr);
        }

        D3D12_ROOT_SIGNATURE_DESC1 gd{};
        gd.NumParameters = static_cast<UINT>(params.size());
        gd.pParameters = params.data();
        gd.NumStaticSamplers = static_cast<UINT>(samplers.size());
        gd.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
        gd.Flags = flags;
        std::string gerr;
        if (!SerializeDesc1(serialize, gd, out.gfxBlob, &gerr)) {
            Diag("warn", "emu: root signature gfx variant fallo: " + gerr);
            out = RootSigRewrite{};
            return false;
        }
        out.rewriteGfx = true;
        return true;
    } catch (...) {
        out = RootSigRewrite{};
        return false;
    }
}

bool BuildRootSignatureVariants(const void* blob, SIZE_T len, RootSigRewrite& out) noexcept {
    return BuildRootSignatureVariantsInternal(blob, len, /*requireMeshVisibility=*/true, out);
}

// Hito 4.1: identidad canonica de root signature. El sample (y otros juegos)
// pasan a CreateRootSignature el bytecode del shader con la root signature
// embebida; hashear el contenedor completo da un hash distinto del blob de root
// signature serializado que usa mesh_warmer (y que rompe layout_hash/cache).
// Si el blob es deserializable, se reserializa su descripcion (misma version)
// y se usa ese blob canonico como original; si no, se conserva el blob crudo.
bool CanonicalRootSigBlob(const void* blob, SIZE_T len, std::vector<uint8_t>& out) noexcept {
    try {
        out.clear();
        if (!blob || len < 16) return false;
        PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize = nullptr;
        PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createDeser = nullptr;
        {
            std::shared_lock<std::shared_mutex> lk(g_apiMu);
            serialize = g_serializeVRS;
            createDeser = g_createDeser;
        }
        if (!serialize || !createDeser) return false;
        ID3D12VersionedRootSignatureDeserializer* raw = nullptr;
        if (FAILED(createDeser(blob, len, IID_PPV_ARGS(&raw))) || !raw) return false;
        ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
        des.Attach(raw);
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = des->GetUnconvertedRootSignatureDesc();
        if (!vd) return false;
        ID3DBlob* blobOut = nullptr;
        ID3DBlob* errOut = nullptr;
        const HRESULT hr = serialize(vd, &blobOut, &errOut);
        if (errOut) errOut->Release();
        if (FAILED(hr) || !blobOut) {
            if (blobOut) blobOut->Release();
            return false;
        }
        const uint8_t* p = static_cast<const uint8_t*>(blobOut->GetBufferPointer());
        const size_t n = blobOut->GetBufferSize();
        if (p && n) out.assign(p, p + n);
        blobOut->Release();
        return !out.empty();
    } catch (...) {
        out.clear();
        return false;
    }
}

bool CanonicalizeRootSignature(const void* blob, SIZE_T len, std::vector<uint8_t>& out) noexcept {
    return CanonicalRootSigBlob(blob, len, out);
}

void RegisterRootSignature(void* rs, UINT nodeMask, const void* originalBlob, SIZE_T originalLen,
                           const RootSigRewrite& rw, ID3D12RootSignature* computeRs) noexcept {
    // RAII: la referencia de computeRs se libera si ocurre una excepcion antes
    // de que RsEmuInfo la adopte (p.ej. make_shared/assign/hash).
    struct ComputeRsGuard {
        ID3D12RootSignature* p = nullptr;
        explicit ComputeRsGuard(ID3D12RootSignature* x) noexcept : p(x) {}
        ~ComputeRsGuard() {
            if (p) p->Release();
        }
        ID3D12RootSignature* Release() noexcept {
            ID3D12RootSignature* x = p;
            p = nullptr;
            return x;
        }
    } computeGuard(computeRs);
    try {
        auto info = std::make_shared<RsEmuInfo>();
        if (originalBlob && originalLen) {
            std::vector<uint8_t> canonical;
            const bool haveCanonical = CanonicalRootSigBlob(originalBlob, originalLen, canonical);
            const void* idPtr = haveCanonical ? static_cast<const void*>(canonical.data()) : originalBlob;
            const SIZE_T idLen = haveCanonical ? static_cast<SIZE_T>(canonical.size()) : originalLen;
            info->originalHashHex = mh::Sha256Hex(idPtr, idLen);
            info->originalHash64 = mh::Sha256First8Le(idPtr, idLen);
            if (idLen <= (4u << 20)) {
                const uint8_t* p = static_cast<const uint8_t*>(idPtr);
                info->originalBlob.assign(p, p + idLen);
            }
            if (mh::DumpIsEnabled()) {
                // Hito 4 opt-in: sidecar <hash16>.orig.bin para mesh_warmer.
                mh::QueueRsSidecar(info->originalHash64, "orig", idPtr, idLen);
                if (!rw.gfxBlob.empty())
                    mh::QueueRsSidecar(info->originalHash64, "gfx", rw.gfxBlob.data(), rw.gfxBlob.size());
                if (!rw.computeBlob.empty())
                    mh::QueueRsSidecar(info->originalHash64, "compute", rw.computeBlob.data(), rw.computeBlob.size());
            }
        }
        info->nodeMask = nodeMask;
        info->numParams = rw.numParams;
        info->emuUav = rw.emuUav;
        info->emuSrv = rw.emuSrv;
        info->emuArgs = rw.emuArgs;
        info->emuOff = rw.emuOff;
        info->params = rw.params;
        info->mesh = rw.rewriteGfx && rw.emuUav >= 0;
        if (rw.rewriteGfx && rw.emuUav >= 0 && rs) {
            // El juego es dueno de rs; el proxy retiene una referencia propia.
            info->gfxVariantRs.AttachAddRef(static_cast<ID3D12RootSignature*>(rs));
            info->computeRs.Attach(computeGuard.Release());  // adopta la referencia del proxy
            info->variantsBuilt = info->computeRs.Get() != nullptr;
        }
        RsState& st = RsS();
        std::unique_lock<std::shared_mutex> lk(st.mu);
        if (!st.map.count(rs) && st.map.size() >= 8192) st.map.erase(st.map.begin());
        st.map[rs] = std::move(info);
    } catch (...) {
    }
}

static std::shared_ptr<RsEmuInfo> GetRsInfo(void* rs) {
    if (!rs) return nullptr;
    RsState& st = RsS();
    std::shared_lock<std::shared_mutex> lk(st.mu);
    auto it = st.map.find(rs);
    if (it == st.map.end()) return nullptr;
    return it->second;
}

// Construye perezosamente las variantes gfx/compute propietarias del proxy
// para una RS sin visibilidad MESH/AMP (p.ej. sample ALL) o incompleta.
static bool EnsureRsVariants(ID3D12Device* dev, const std::shared_ptr<RsEmuInfo>& info,
                             const EmuDeviceOps& ops) {
    if (!info) return false;
    std::lock_guard<std::mutex> lk(info->mu);
    if (info->variantsBuilt && info->gfxVariantRs && info->computeRs && info->emuUav >= 0) return true;
    if (info->originalBlob.empty() || !ops.createRootSignature || !dev) return false;
    RootSigRewrite rw;
    if (!BuildRootSignatureVariantsInternal(info->originalBlob.data(), info->originalBlob.size(),
                                            /*requireMeshVisibility=*/false, rw))
        return false;
    if (!rw.rewriteGfx || rw.gfxBlob.empty() || rw.emuUav < 0 || rw.computeBlob.empty()) return false;
    ID3D12RootSignature* gfx = nullptr;
    HRESULT hr = ops.createRootSignature(dev, info->nodeMask, rw.gfxBlob.data(), rw.gfxBlob.size(), IID_PPV_ARGS(&gfx));
    if (FAILED(hr) || !gfx) {
        if (gfx) gfx->Release();
        char msg[128];
        snprintf(msg, sizeof msg, "emu: EnsureRsVariants gfx RS fallo 0x%08x", (unsigned)hr);
        Diag("warn", msg);
        return false;
    }
    ID3D12RootSignature* comp = nullptr;
    hr = ops.createRootSignature(dev, info->nodeMask, rw.computeBlob.data(), rw.computeBlob.size(), IID_PPV_ARGS(&comp));
    if (FAILED(hr) || !comp) {
        if (comp) comp->Release();
        gfx->Release();
        char msg[128];
        snprintf(msg, sizeof msg, "emu: EnsureRsVariants compute RS fallo 0x%08x", (unsigned)hr);
        Diag("warn", msg);
        return false;
    }
    info->gfxVariantRs.Attach(gfx);
    info->computeRs.Attach(comp);
    info->numParams = rw.numParams;
    info->emuUav = rw.emuUav;
    info->emuSrv = rw.emuSrv;
    info->emuArgs = rw.emuArgs;
    info->emuOff = rw.emuOff;
    info->params = rw.params;
    info->mesh = true;
    info->variantsBuilt = true;
    if (mh::DumpIsEnabled() && info->originalHash64 != 0) {
        // Hito 4 opt-in: sidecars perezosos (RS ALL sin visibilidad MESH).
        mh::QueueRsSidecar(info->originalHash64, "gfx", rw.gfxBlob.data(), rw.gfxBlob.size());
        if (!rw.computeBlob.empty())
            mh::QueueRsSidecar(info->originalHash64, "compute", rw.computeBlob.data(), rw.computeBlob.size());
    }
    return true;
}

HRESULT HandleCreateMeshPipelineState(ID3D12Device2* dev, const StreamView& sv,
                                     const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out,
                                     const EmuDeviceOps& ops) noexcept {
#ifdef MESH_HYBRID_WITH_DXIL
    bool standInCreated = false;
    try {
        constexpr SIZE_T kMaxBytecodeBytes = 64u << 20;  // 64 MiB (M2)
        const D3D12_SHADER_BYTECODE* ms = sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS);
        const D3D12_SHADER_BYTECODE* ps = sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS);
        const D3D12_SHADER_BYTECODE* as = sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS);
        auto bcOk = [](const D3D12_SHADER_BYTECODE* b) {
            return !b || (b->pShaderBytecode != nullptr && ValidBytecodeLength(static_cast<uint64_t>(b->BytecodeLength)));
        };
        if (!ms || !ms->pShaderBytecode || !ms->BytecodeLength || ms->BytecodeLength > kMaxBytecodeBytes) {
            // M2: MS nulo o longitud fuera de limite => fallo seguro con log.
            QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(E_INVALIDARG),
                         "CreatePipelineState(invalid_ms_bytecode)", std::string(), std::string(),
                         static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED), true, 0, false,
                         "invalid_ms_bytecode");
            track::OnPsoCreated(nullptr, desc, E_INVALIDARG);
            return E_INVALIDARG;
        }
        if (!bcOk(ps) || !bcOk(as)) {
            const uint8_t* mp = static_cast<const uint8_t*>(ms->pShaderBytecode);
            const std::string mh = mh::Sha256Hex(mp, ms->BytecodeLength);
            QueueFailure(mh, std::string(), std::string(), static_cast<int32_t>(E_INVALIDARG),
                         "CreatePipelineState(invalid_ps_as_bytecode)", std::string(), std::string(),
                         static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED), true, 0, false,
                         !bcOk(ps) ? "invalid_ps_bytecode" : "invalid_as_bytecode");
            track::OnPsoCreated(nullptr, desc, E_INVALIDARG);
            return E_INVALIDARG;
        }
        if (!ops.createGfxPso || !ops.createComputePso) return E_FAIL;

        const uint8_t* msPtr = static_cast<const uint8_t*>(ms->pShaderBytecode);
        const std::string msHex = mh::Sha256Hex(msPtr, ms->BytecodeLength);
        const uint64_t msHash64 = mh::Sha256First8Le(msPtr, ms->BytecodeLength);
        std::string psHex;
        uint64_t psHash64 = 0;
        std::vector<uint8_t> psRaw;
        if (ps && ps->pShaderBytecode && ps->BytecodeLength) {
            psRaw.assign(static_cast<const uint8_t*>(ps->pShaderBytecode),
                         static_cast<const uint8_t*>(ps->pShaderBytecode) + ps->BytecodeLength);
            psHex = mh::Sha256Hex(psRaw.data(), psRaw.size());
            psHash64 = mh::Sha256First8Le(psRaw.data(), psRaw.size());
        }
        std::string asHex;
        uint64_t asHash64 = 0;
        std::vector<uint8_t> asRaw;
        if (as && as->pShaderBytecode && as->BytecodeLength) {
            asRaw.assign(static_cast<const uint8_t*>(as->pShaderBytecode),
                         static_cast<const uint8_t*>(as->pShaderBytecode) + as->BytecodeLength);
            asHex = mh::Sha256Hex(asRaw.data(), asRaw.size());
            asHash64 = mh::Sha256First8Le(asRaw.data(), asRaw.size());
        }
        const bool hasAs = !asRaw.empty();

        // Metadata del MS (parseo desde desensamblado DXC).
        MsMeta meta;
        std::string metaErr;
        bool metaOk = ExtractMsMeta(msPtr, ms->BytecodeLength, meta, &metaErr);
        if (!metaOk) {
            Diag("warn", "emu: metadata MS no parseada (" + metaErr + "); se usara FALLBACK");
        }
        // M9: misma fuente que el conversor (tipos half/i16 reales sin debug o
        // flag de baja precision 0x20) cuando la metadata se pudo parsear;
        // fallback a SFI0 0x40000 si no. Se registra discrepancia SFI0/disasm.
        const bool sfiNeedsLower16 = ShaderNeedsNative16(msPtr, ms->BytecodeLength);
        const bool msNeedsLower16 = metaOk ? meta.needsLower16 : sfiNeedsLower16;
        if (metaOk && meta.needsLower16 != sfiNeedsLower16 && g_needsLower16MismatchLog.Allow()) {
            Diag("warn", std::string("emu: needs_lower16 discrepancia SFI0=") +
                             (sfiNeedsLower16 ? "1" : "0") + " disasm=" + (meta.needsLower16 ? "1" : "0") +
                             "; layout usa disasm (conversor)");
        }

        // Root signature original y variantes (reescrita en caliente solo si
        // tenia visibilidad MESH/AMP; si no, variantes perezosas propias M5).
        ID3D12RootSignature* rs = sv.rootSignature();
        std::shared_ptr<RsEmuInfo> rsInfo = GetRsInfo(rs);
        const bool rsFound = rsInfo != nullptr;
        const uint64_t rootSigHash64 = rsFound ? rsInfo->originalHash64 : 0;
        const std::string rootSigHex = rsFound ? rsInfo->originalHashHex : std::string();

        // layout_hash canonico (con valores 0 si la metadata no se pudo parsear).
        const uint64_t layoutHash = mh::dxil::ComputeLayoutHash(
            registry::kConvertAbiCurrent, msHash64, psHash64, asHash64, rootSigHash64, meta.numthreadsX,
            meta.numthreadsY, meta.numthreadsZ, meta.shaderMaxVerts, meta.shaderMaxPrims,
            metaOk ? meta.outputTopology : static_cast<uint16_t>(3), msNeedsLower16);
        const std::string layoutHex = Hex64(layoutHash);

        const registry::RegistryTable* reg = registry::GlobalRegistry();
        registry::Resolution res;
        if (reg) res = reg->Resolve(layoutHash);
        const registry::MregEntry* entry = res.found ? res.entry : nullptr;
        const uint64_t mgid = entry ? entry->identity.mesh_group_id : 0;
        const bool hasMgid = entry != nullptr && mgid != 0;

        bool metaMismatch = false;
        if (entry && metaOk) {
            const registry::MregGeometry& g = entry->geometry;
            if (g.numthreads_x != meta.numthreadsX || g.numthreads_y != meta.numthreadsY ||
                g.numthreads_z != meta.numthreadsZ || g.shader_max_verts != meta.shaderMaxVerts ||
                g.shader_max_prims != meta.shaderMaxPrims || g.output_topology != meta.outputTopology) {
                metaMismatch = true;
            }
        }
        if (metaMismatch) {
            const uint32_t fl = (entry ? entry->classify.flags : 0u) |
                                static_cast<uint32_t>(registry::MregFlags::LAYOUT_MISMATCH);
            QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(E_INVALIDARG),
                         "CreatePipelineState(metadata_mismatch)", layoutHex, rootSigHex, fl, true, mgid, hasMgid,
                         "metadata_mismatch");
        }

        // Stream base para stand-in (conserva la RS del juego) y para el PSO
        // gfx emulado (sustituye ROOT_SIGNATURE por la variante gfx del proxy).
        std::vector<char> baseStream;
        std::vector<char> emuBaseStream;
        baseStream.reserve(desc ? desc->SizeInBytes : sv.total);
        emuBaseStream.reserve(desc ? desc->SizeInBytes : sv.total);
        for (const StreamItem& it : sv.items) {
            switch (it.type) {
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
                AppendRaw(baseStream, it.ptr, it.size);
                break;
            default:
                AppendRaw(baseStream, it.ptr, it.size);
                AppendRaw(emuBaseStream, it.ptr, it.size);
                break;
            }
        }

        // 1) PSO stand-in para el juego (VS nulo de dxil, sin PS).
        const std::vector<uint8_t> nullVs = mh::dxil::NullVsBytecode();
        if (nullVs.empty()) {
            QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(E_FAIL), "CreatePipelineState(null_vs)",
                         layoutHex, rootSigHex,
                         (entry ? entry->classify.flags : 0u) |
                             static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED),
                         true, mgid, hasMgid, "null_vs_empty");
            return E_FAIL;
        }
        std::vector<char> standBuf = baseStream;
        {
            D3D12_SHADER_BYTECODE vs{};
            vs.pShaderBytecode = nullVs.data();
            vs.BytecodeLength = nullVs.size();
            AppendSubobj(standBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vs);
            AppendSubobj(standBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                         D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        }
        const D3D12_PIPELINE_STATE_STREAM_DESC standDesc = MakeStreamDesc(standBuf, standBuf.size());
        HRESULT hrStand = ops.createGfxPso(dev, &standDesc, riid, out);
        void* gamePso = (SUCCEEDED(hrStand) && out) ? *out : nullptr;
        if (FAILED(hrStand) || !gamePso) {
            QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(hrStand), "CreatePipelineState(stand_in)",
                         layoutHex, rootSigHex,
                         (entry ? entry->classify.flags : 0u) |
                             static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED),
                         true, mgid, hasMgid, "stand_in_failed");
            track::OnPsoCreated(nullptr, desc, hrStand);
            return hrStand;
        }
        standInCreated = true;

        // Variantes de root signature propias/reescritas (lazy si el sample usa
        // visibilidad ALL sin visibilidad MESH explicita).
        const bool rsReady = EnsureRsVariants(dev, rsInfo, ops);
        ID3D12RootSignature* gameRs = rs;
        ID3D12RootSignature* gfxVariantRs = rsReady && rsInfo ? rsInfo->gfxVariantRs.Get() : nullptr;
        ID3D12RootSignature* computeVariantRs = rsReady && rsInfo ? rsInfo->computeRs.Get() : nullptr;
        int emuUav = rsReady && rsInfo ? rsInfo->emuUav : -1;
        int emuSrv = rsReady && rsInfo ? rsInfo->emuSrv : -1;
        int emuArgs = rsReady && rsInfo ? rsInfo->emuArgs : -1;
        int emuOff = rsReady && rsInfo ? rsInfo->emuOff : -1;
        if (gfxVariantRs) {
            AppendSubobj(emuBaseStream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, gfxVariantRs);
        }

        auto emu = std::make_shared<EmuPso>();
        emu->layoutHash = layoutHash;
        emu->layoutHashHex = layoutHex;
        emu->meshGroupId = mgid;
        emu->msHash64 = msHash64;
        emu->psHash64 = psHash64;
        emu->asHash64 = asHash64;
        emu->rootSigHash64 = rootSigHash64;
        emu->msHashHex = msHex;
        emu->psHashHex = psHex;
        emu->asHashHex = asHex;
        emu->rootSigHashHex = rootSigHex;
        emu->hasEntry = entry != nullptr;
        emu->entryFlags = entry ? entry->classify.flags : 0u;
        emu->classification = res.inputClassification;
        emu->useFastPath = res.useFastPath;
        emu->rejected = res.rejected;
        if (entry) {
            emu->entryIndexSize = entry->geometry.index_size;
            emu->entryUviSize = entry->geometry.unique_vertex_index_size;
        }
        emu->rsInfo = rsInfo;
        emu->gameRs = gameRs;
        emu->gfxRs = gfxVariantRs;
        emu->computeRs = computeVariantRs;
        emu->emuUav = emuUav;
        emu->emuSrv = emuSrv;
        emu->emuArgs = emuArgs;
        emu->emuOff = emuOff;

        if (!rsReady || !gfxVariantRs || !computeVariantRs || emuUav < 0 || emuSrv < 0 || emuArgs < 0 ||
            emuOff < 0) {
            emu->buildNote = "root_signature_not_rewritten";
            QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(E_FAIL), "CreatePipelineState(root_signature)",
                         layoutHex, rootSigHex, emu->entryFlags, true, mgid, hasMgid, emu->buildNote);
        }

        // 2) Conversion DXIL (sincronica, cacheada en cache/translated).
        // C5: allow_fast=true siempre que el MS sea convertible a FAST (sin AS,
        // metadata/topologia validas) para que el bundle de cache incluya ambas
        // variantes aunque aun no exista registro; la DECISION de usar FAST en
        // DispatchMesh sigue exigiendo entrada validada + artifact_crc32.
        const bool allowFastConv = metaOk && !hasAs && meta.outputTopology == 3;
        const bool fastCandidate = allowFastConv && rsReady && !metaMismatch && entry != nullptr && res.found &&
                                   res.useFastPath && !res.rejected;
        // Hito 5A Fase 2: solo se confia en que el asset es finito (permite FAST
        // NanFree sin clamping NaN/Inf por vertice) si TODAS las garantias del
        // registro se cumplen: entrada STATIC_FAST_PATH verificada (ASSET_VERIFIED)
        // sin deformacion/fallback obligatorio, layout-hash/metadata coherentes,
        // sin AS y con root signatures emu listas. En cualquier otro caso se pide
        // bundle sanitizado (fail-safe).
        const bool trustAssetFinite =
            entry != nullptr && metaOk && !hasAs && !metaMismatch && rsReady && res.found &&
            res.useFastPath && !res.rejected &&
            entry->classify.classification ==
                static_cast<uint32_t>(registry::MregClassification::STATIC_FAST_PATH) &&
            (entry->classify.flags & static_cast<uint32_t>(registry::MregFlags::ASSET_VERIFIED)) != 0u &&
            !registry::IsFallbackRequired(entry->classify.flags);
        mh::dxil::ConvertRequest req;
        req.ms_bytecode.assign(msPtr, msPtr + ms->BytecodeLength);
        req.ps_bytecode = psRaw;
        req.as_bytecode = asRaw;
        req.layout_hash = layoutHash;
        req.mesh_group_id = mgid;
        req.dxil_ms_hash = msHash64;
        req.dxil_ps_hash = psHash64;
        req.root_sig_hash = rootSigHash64;
        req.shader_max_verts = metaOk ? meta.shaderMaxVerts : 0;
        req.shader_max_prims = metaOk ? meta.shaderMaxPrims : 0;
        req.index_size = 4;
        req.uvi_size = 4;
        req.output_topology = 3;
        req.needs_lower16 = true;
        req.allow_fast = allowFastConv;
        req.force_fallback = !allowFastConv;  // solo si FAST es imposible (parseo/AS/topologia)
        req.trust_asset_finite = trustAssetFinite;
        req.flags_hint = entry ? entry->classify.flags : 0u;
        {
            std::lock_guard<std::mutex> lk(g_pathMu);
            req.cache_root = g_cacheRoot;
            req.failed_dir = g_failedDir;
            req.log_dir = g_logDir;
        }
        mh::dxil::ConvertResult conv;
        bool convThrew = false;
        try {
            conv = mh::dxil::ConvertMeshShader(req);
        } catch (...) {
            convThrew = true;
            conv = mh::dxil::ConvertResult{};
            conv.ok = false;
            conv.hresult = static_cast<int32_t>(E_FAIL);
            conv.reason = "exception";
        }

        if (!conv.ok) {
            // B1: el conversor ya escribe <mgid|unknown>_<ms_hash16>.json en
            // failed_dir (contrato 3.8); no se duplica JSON. Si lanzo excepcion
            // antes de escribir, el proxy deja constancia con el nombre contrato.
            if (convThrew) {
                QueueFailure(msHex, psHex, asHex, conv.hresult, "CreatePipelineState(dxil_converter)", layoutHex,
                             rootSigHex, conv.flags | emu->entryFlags, true, mgid, hasMgid, conv.reason, true);
            } else {
                char hrb[24];
                snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(conv.hresult)));
                Diag("warn", std::string("emu: ConvertMeshShader fallo hr=") + hrb + " reason=" + conv.reason +
                                 " layout=" + layoutHex + " (JSON en failed_dir del conversor)");
            }
            emu->buildNote = "convert_failed";
        } else {
            const bool nanFreeFast =
                conv.ok && ((conv.meta.fast.flags & mh::dxil::kVariantFlagNanFreeFast) != 0u);
            char fastFlagsHex[16];
            std::snprintf(fastFlagsHex, sizeof fastFlagsHex, "0x%x",
                          static_cast<unsigned>(conv.meta.fast.flags));
            Diag("info", "emu: ConvertMeshShader layout=" + layoutHex +
                             " from_cache=" + (conv.from_cache ? "1" : "0") +
                             " allow_fast=" + (req.allow_fast ? "1" : "0") +
                             " force_fallback=" + (req.force_fallback ? "1" : "0") +
                             " needs_lower16=" + (msNeedsLower16 ? "1" : "0") +
                             " ok=1 flags=" + std::to_string(conv.flags) +
                             " nan_free=" + (nanFreeFast ? "1" : "0") +
                             " fast_flags=" + fastFlagsHex +
                             " fast_bytes=" + std::to_string(conv.meta.fast.cs_size) + "/" +
                             std::to_string(conv.meta.fast.vs_size) +
                             " fallback_bytes=" + std::to_string(conv.meta.fallback.cs_size) + "/" +
                             std::to_string(conv.meta.fallback.vs_size) + " " + DxcInfoString());
        }

        const bool metaAbiOk =
            (conv.meta.magic == mh::dxil::kMetaMagic && conv.meta.version == mh::dxil::kMetaVersion &&
             conv.meta.header_size == mh::dxil::kMetaHeaderSize &&
             conv.meta.convert_abi == registry::kConvertAbiCurrent &&
             conv.meta.layout_hash == layoutHash &&
             (conv.artifact_crc32 == 0 || conv.artifact_crc32 == conv.meta.bundle_crc32));

        // 3) Validacion FAST / FALLBACK.
        bool fastValid = false;
        bool fallbackValid = false;
        if (conv.ok && !emu->rejected) {
            FastCheckInput f;
            f.resolveFound = res.found;
            f.resolveUseFastPath = res.useFastPath;
            f.resolveRejected = res.rejected;
            f.resolveEffectiveClassification = static_cast<uint32_t>(res.effectiveClassification);
            f.entryPresent = entry != nullptr;
            if (entry) {
                const registry::MregIdentity& id = entry->identity;
                const registry::MregGeometry& g = entry->geometry;
                f.entryClassification = entry->classify.classification;
                f.entryFlags = entry->classify.flags;
                f.entryConvertAbi = entry->classify.convert_abi;
                f.entryMeshGroupId = id.mesh_group_id;
                f.entryLayoutHash = id.layout_hash;
                f.entryMsHash = id.dxil_ms_hash;
                f.entryPsHash = id.dxil_ps_hash;
                f.entryAsHash = id.dxil_as_hash;
                f.entryRootSigHash = id.root_sig_hash;
                f.entryVertexStride = g.vertex_stride;
                f.entryArtifactCrc32 = entry->name_artifact.artifact_crc32;
                f.entryMaxVerts = g.shader_max_verts;
                f.entryMaxPrims = g.shader_max_prims;
                f.entryNumThreadsX = g.numthreads_x;
                f.entryNumThreadsY = g.numthreads_y;
                f.entryNumThreadsZ = g.numthreads_z;
                f.entryOutputTopology = g.output_topology;
            }
            f.convertOk = conv.ok && metaAbiOk;
            f.streamHasAs = hasAs;
            f.convertAbiCurrent = registry::kConvertAbiCurrent;
            f.convertAbi = conv.meta.convert_abi;
            f.computedLayoutHash = layoutHash;
            f.computedMsHash = msHash64;
            f.computedPsHash = psHash64;
            f.computedAsHash = asHash64;
            f.computedRootSigHash = rootSigHash64;
            f.metaParsed = metaOk;
            f.parsedNumThreadsX = meta.numthreadsX;
            f.parsedNumThreadsY = meta.numthreadsY;
            f.parsedNumThreadsZ = meta.numthreadsZ;
            f.parsedMaxVerts = meta.shaderMaxVerts;
            f.parsedMaxPrims = meta.shaderMaxPrims;
            f.parsedOutputTopology = meta.outputTopology;
            f.metaMagic = conv.meta.magic;
            f.metaVersion = conv.meta.version;
            f.metaHeaderSize = conv.meta.header_size;
            f.metaConvertAbi = conv.meta.convert_abi;
            f.metaLayoutHash = conv.meta.layout_hash;
            f.metaBundleCrc32 = conv.meta.bundle_crc32;
            f.artifactCrc32 = conv.artifact_crc32;
            f.fastAvailable = (conv.meta.fast.flags & mh::dxil::kVariantFlagAvailable) != 0;
            f.fastIndexOnly = (conv.meta.fast.flags & mh::dxil::kVariantFlagIndexOnly) != 0;
            f.fastMaxVerts = conv.meta.fast.max_verts;
            f.fastMaxPrims = conv.meta.fast.max_prims;
            f.fastVertexBytes = conv.meta.fast.vertex_bytes;
            f.fastMaxGroups = conv.meta.fast.max_groups;
            f.fastIdxRegion = conv.meta.fast.idx_region;
            f.fastNumThreadsX = conv.meta.fast.numthreads_x;
            f.fastNumThreadsY = conv.meta.fast.numthreads_y;
            f.fastNumThreadsZ = conv.meta.fast.numthreads_z;
            f.fastCsSize = conv.meta.fast.cs_size;
            f.fastVsSize = conv.meta.fast.vs_size;
            f.actualCsSize = static_cast<uint32_t>(conv.fast_cs.size());
            f.actualVsSize = static_cast<uint32_t>(conv.fast_vs.size());
            f.fastIndexSize = conv.meta.fast.index_size;
            f.fastIndexR16 = (conv.meta.fast.flags & mh::dxil::kVariantFlagIndexR16) != 0u;
            f.fastCompacted = (conv.meta.fast.flags & mh::dxil::kVariantFlagCompacted) != 0u;
            f.fastDrawArgsOffset = conv.meta.fast.draw_args_offset;
            f.fastTrashOffset = conv.meta.fast.trash_offset;

            const FastReject frej = ValidateFastVariant(f);
            fastValid = (frej == FastReject::kNone) && !hasAs && !emu->rejected;
            if (fastCandidate && frej != FastReject::kNone) {
                QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(E_FAIL), "CreatePipelineState(fast_validation)",
                             layoutHex, rootSigHex, emu->entryFlags, true, mgid, hasMgid, FastRejectName(frej));
            }
            // Validacion FALLBACK.
            FallbackCheckInput fb;
            fb.convertOk = conv.ok && metaAbiOk;
            fb.metaMagic = conv.meta.magic;
            fb.metaVersion = conv.meta.version;
            fb.metaHeaderSize = conv.meta.header_size;
            fb.metaConvertAbi = conv.meta.convert_abi;
            fb.convertAbiCurrent = registry::kConvertAbiCurrent;
            fb.metaLayoutHash = conv.meta.layout_hash;
            fb.computedLayoutHash = layoutHash;
            fb.fallbackAvailable = (conv.meta.fallback.flags & mh::dxil::kVariantFlagAvailable) != 0;
            fb.fallbackMaxVerts = conv.meta.fallback.max_verts;
            fb.fallbackMaxPrims = conv.meta.fallback.max_prims;
            fb.fallbackVertexBytes = conv.meta.fallback.vertex_bytes;
            fb.fallbackMaxGroups = conv.meta.fallback.max_groups;
            fb.fallbackIdxRegion = conv.meta.fallback.idx_region;
            fb.fallbackNumThreadsX = conv.meta.fallback.numthreads_x;
            fb.fallbackNumThreadsY = conv.meta.fallback.numthreads_y;
            fb.fallbackNumThreadsZ = conv.meta.fallback.numthreads_z;
            fb.fallbackCsSize = conv.meta.fallback.cs_size;
            fb.fallbackVsSize = conv.meta.fallback.vs_size;
            fb.actualCsSize = static_cast<uint32_t>(conv.fallback_cs.size());
            fb.actualVsSize = static_cast<uint32_t>(conv.fallback_vs.size());
            fb.metaParsed = metaOk;
            fb.parsedMaxVerts = meta.shaderMaxVerts;
            fb.parsedMaxPrims = meta.shaderMaxPrims;
            fb.parsedNumThreadsX = meta.numthreadsX;
            fb.parsedNumThreadsY = meta.numthreadsY;
            fb.parsedNumThreadsZ = meta.numthreadsZ;
            fb.parsedOutputTopology = meta.outputTopology;
            fb.entryPresent = entry != nullptr;
            if (entry) {
                fb.entryVertexStride = entry->geometry.vertex_stride;
                fb.entryMaxVerts = entry->geometry.shader_max_verts;
                fb.entryMaxPrims = entry->geometry.shader_max_prims;
                fb.entryNumThreadsX = entry->geometry.numthreads_x;
                fb.entryNumThreadsY = entry->geometry.numthreads_y;
                fb.entryNumThreadsZ = entry->geometry.numthreads_z;
                fb.entryOutputTopology = entry->geometry.output_topology;
            }
            fb.scratchCap = mh::dxil::kScratchCap;
            fb.fallbackIndexSize = conv.meta.fallback.index_size;
            fb.fallbackIndexR16 = (conv.meta.fallback.flags & mh::dxil::kVariantFlagIndexR16) != 0u;
            fb.fallbackCompacted = (conv.meta.fallback.flags & mh::dxil::kVariantFlagCompacted) != 0u;
            fb.fallbackDrawArgsOffset = conv.meta.fallback.draw_args_offset;
            fb.fallbackTrashOffset = conv.meta.fallback.trash_offset;
            const FastReject brej = ValidateFallbackVariant(fb);
            fallbackValid = (brej == FastReject::kNone);
            if (brej != FastReject::kNone) {
                QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(E_FAIL),
                             "CreatePipelineState(fallback_validation)", layoutHex, rootSigHex, emu->entryFlags, true,
                             mgid, hasMgid, FastRejectName(brej));
            }
            if (conv.meta.fallback.flags & mh::dxil::kVariantFlagNanSanitized) {
                Diag("info", "emu: NaN sanitization activa layout=" + layoutHex);
            }
        }

        // 4) Crear PSOs emulados (CS + gfx) por variante.
        std::vector<uint8_t> psUsed;
        bool psLowered = false;
        LowerPsIfNeeded(dev, ps, psUsed, psLowered);
        if (psLowered) {
            // el bytecode del PS bajo no cambia layout_hash (calculado sobre el original)
        }
        // Clave de cache/pso_cache.bin para CS: bundle_crc32 del conversor
        // (fallback a artifact_crc32 si fuese 0); los PSOs gfx no usan cache.
        const uint32_t psoBundleCrc = conv.meta.bundle_crc32 != 0u ? conv.meta.bundle_crc32 : conv.artifact_crc32;

        if (fastValid && rsReady && !emu->rejected) {
            HRESULT hrCs = E_FAIL;
            ComPtr<ID3D12PipelineState> cs;
            cs.Attach(CreateCsPso(dev, computeVariantRs, conv.fast_cs, hrCs, ops, layoutHash, psoBundleCrc,
                                  mh::pso_cache::PsoStage::CsFast, 0));
            if (!cs) {
                QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(hrCs),
                             "CreatePipelineState(emu_cs_fast)", layoutHex, rootSigHex,
                             emu->entryFlags | static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED), true, mgid,
                             hasMgid, "emu_cs_fast_failed");
                DumpFailed(msHex, "ms", msPtr, ms->BytecodeLength);
                fastValid = false;
            } else {
                HRESULT hrGfx = E_FAIL;
                ComPtr<ID3D12PipelineState> gfx;
                gfx.Attach(CreateGfxPso(dev, emuBaseStream, psUsed, conv.fast_vs, hrGfx, ops));
                if (!gfx) {
                    QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(hrGfx),
                                 "CreatePipelineState(emu_gfx_fast)", layoutHex, rootSigHex,
                                 emu->entryFlags | static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED), true,
                                 mgid, hasMgid, "emu_gfx_fast_failed");
                    DumpFailed(msHex, "ms", msPtr, ms->BytecodeLength);
                    if (!conv.fast_cs.empty()) DumpFailed(mh::Sha256Hex(conv.fast_cs.data(), conv.fast_cs.size()), "cs",
                                                          conv.fast_cs.data(), conv.fast_cs.size());
                    if (!conv.fast_vs.empty()) DumpFailed(mh::Sha256Hex(conv.fast_vs.data(), conv.fast_vs.size()), "vs",
                                                          conv.fast_vs.data(), conv.fast_vs.size());
                    fastValid = false;
                } else {
                    emu->fast.cs = std::move(cs);
                    emu->fast.gfx = std::move(gfx);
                    emu->fast.maxVerts = conv.meta.fast.max_verts;
                    emu->fast.maxPrims = conv.meta.fast.max_prims;
                    emu->fast.maxGroups = conv.meta.fast.max_groups;
                    emu->fast.idxRegion = conv.meta.fast.idx_region;
                    emu->fast.vertexBytes = conv.meta.fast.vertex_bytes;
                    emu->fast.indexSize = conv.meta.fast.index_size;
                    emu->fast.compacted = (conv.meta.fast.flags & mh::dxil::kVariantFlagCompacted) != 0u;
                    emu->fast.indexR16 = (conv.meta.fast.flags & mh::dxil::kVariantFlagIndexR16) != 0u;
                    emu->fast.available = true;
                }
            }
        }
        if (fallbackValid && rsReady && !emu->rejected) {
            HRESULT hrCs = E_FAIL;
            ComPtr<ID3D12PipelineState> cs;
            cs.Attach(CreateCsPso(dev, computeVariantRs, conv.fallback_cs, hrCs, ops, layoutHash, psoBundleCrc,
                                  mh::pso_cache::PsoStage::CsFallback, 0));
            if (!cs) {
                QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(hrCs),
                             "CreatePipelineState(emu_cs_fallback)", layoutHex, rootSigHex,
                             emu->entryFlags | static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED), true, mgid,
                             hasMgid, "emu_cs_fallback_failed");
                DumpFailed(msHex, "ms", msPtr, ms->BytecodeLength);
                fallbackValid = false;
            } else {
                HRESULT hrGfx = E_FAIL;
                ComPtr<ID3D12PipelineState> gfx;
                gfx.Attach(CreateGfxPso(dev, emuBaseStream, psUsed, conv.fallback_vs, hrGfx, ops));
                if (!gfx) {
                    QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(hrGfx),
                                 "CreatePipelineState(emu_gfx_fallback)", layoutHex, rootSigHex,
                                 emu->entryFlags | static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED), true,
                                 mgid, hasMgid, "emu_gfx_fallback_failed");
                    DumpFailed(msHex, "ms", msPtr, ms->BytecodeLength);
                    if (!conv.fallback_cs.empty())
                        DumpFailed(mh::Sha256Hex(conv.fallback_cs.data(), conv.fallback_cs.size()), "cs",
                                   conv.fallback_cs.data(), conv.fallback_cs.size());
                    if (!conv.fallback_vs.empty())
                        DumpFailed(mh::Sha256Hex(conv.fallback_vs.data(), conv.fallback_vs.size()), "vs",
                                   conv.fallback_vs.data(), conv.fallback_vs.size());
                    fallbackValid = false;
                } else {
                    emu->fallback.cs = std::move(cs);
                    emu->fallback.gfx = std::move(gfx);
                    emu->fallback.maxVerts = conv.meta.fallback.max_verts;
                    emu->fallback.maxPrims = conv.meta.fallback.max_prims;
                    emu->fallback.maxGroups = conv.meta.fallback.max_groups;
                    emu->fallback.idxRegion = conv.meta.fallback.idx_region;
                    emu->fallback.vertexBytes = conv.meta.fallback.vertex_bytes;
                    emu->fallback.indexSize = 4;
                    emu->fallback.compacted = false;
                    emu->fallback.indexR16 = false;
                    emu->fallback.available = true;
                }
            }
        }

        if (!emu->fast.available && !emu->fallback.available && emu->buildNote.empty()) {
            emu->buildNote = emu->rejected ? "rejected" : (!conv.ok ? "convert_failed" : "psos_not_ready");
            if (emu->rejected || res.rejected) {
                QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(E_INVALIDARG), "CreatePipelineState(rejected)",
                             layoutHex, rootSigHex, emu->entryFlags, true, mgid, hasMgid, "rejected_by_registry");
            }
        }

        // 5) Registrar stand-in -> EmuPso en O(1). Ownership retenida hasta el
        // final del proceso (C4) para no liberar PSOs en uso por command lists.
        RetainEmuPso(emu);
        RegisterEmuPso(gamePso, emu);
        {
            ID3D12PipelineState* q = nullptr;
            if (SUCCEEDED(static_cast<IUnknown*>(gamePso)->QueryInterface(IID_PPV_ARGS(&q))) && q) {
                if (static_cast<void*>(q) != gamePso) RegisterEmuPso(static_cast<void*>(q), emu);
                q->Release();
            }
        }
        Diag("info", "emu: mesh PSO ms=" + msHex.substr(0, 16) + " layout=" + layoutHex +
                         " fast=" + (emu->fast.available ? "1" : "0") +
                         " fallback=" + (emu->fallback.available ? "1" : "0") +
                         (emu->buildNote.empty() ? std::string() : " note=" + emu->buildNote));
        track::OnPsoCreated(gamePso, desc, hrStand);
        return hrStand;
    } catch (...) {
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(E_FAIL),
                     "CreatePipelineState(exception)", std::string(), std::string(), 0, false, 0, false,
                     "exception_in_handle_mesh_pso");
        if (standInCreated && out && *out) {
            try {
                static_cast<IUnknown*>(*out)->Release();
            } catch (...) {
            }
            *out = nullptr;
        }
        return E_FAIL;
    }
#else
    (void)sv;
    if (!ops.createGfxPso) return E_FAIL;
    const HRESULT hr = ops.createGfxPso(dev, desc, riid, out);
    void* pso = (SUCCEEDED(hr) && out) ? *out : nullptr;
    track::OnPsoCreated(pso, desc, hr);
    return hr;
#endif
}

void RegisterCommandSignature(void* sig, const D3D12_COMMAND_SIGNATURE_DESC* desc, bool mesh) noexcept {
    if (!sig) return;
    try {
        if (!mesh) {
            // L-3: si la direccion se reutiliza para una firma no-mesh, invalidar
            // la entrada antigua para no interceptar un ExecuteIndirect normal.
            std::unique_lock<std::shared_mutex> lk(g_sigMu);
            g_meshSigs.erase(sig);
            return;
        }
        MeshSigInfo info;
        if (desc) {
            info.stride = desc->ByteStride;
            // Firma simple emulable: 1 argumento DISPATCH_MESH con stride 12
            // ({x,y,z} del record del juego). Cualquier otra layout se salta.
            info.simple = desc->NumArgumentDescs == 1 && desc->pArgumentDescs &&
                          desc->pArgumentDescs[0].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH &&
                          desc->ByteStride == 12;
        }
        std::unique_lock<std::shared_mutex> lk(g_sigMu);
        if (!g_meshSigs.count(sig) && g_meshSigs.size() >= 4096) g_meshSigs.clear();
        g_meshSigs[sig] = info;
    } catch (...) {
    }
}

bool IsMeshCommandSignature(const void* sig) noexcept {
    if (!sig) return false;
    try {
        std::shared_lock<std::shared_mutex> lk(g_sigMu);
        return g_meshSigs.find(sig) != g_meshSigs.end();
    } catch (...) {
        return false;
    }
}

bool GetMeshCommandSignatureInfo(const void* sig, uint32_t* stride, bool* simple) noexcept {
    if (!sig) return false;
    try {
        std::shared_lock<std::shared_mutex> lk(g_sigMu);
        auto it = g_meshSigs.find(sig);
        if (it == g_meshSigs.end()) return false;
        if (stride) *stride = it->second.stride;
        if (simple) *simple = it->second.simple;
        return true;
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// Recursos por dispositivo
// ---------------------------------------------------------------------------
static std::shared_ptr<EmuDevice> GetOrCreateEmuDevice(ID3D12Device* dev, const EmuClOps& ops) {
    if (!dev) return nullptr;
    std::shared_ptr<EmuDevice> d;
    {
        DevState& st = DevS();
        std::lock_guard<std::mutex> lk(st.mu);
        auto it = st.map.find(static_cast<void*>(dev));
        if (it != st.map.end()) {
            d = it->second;
        } else {
            d = std::make_shared<EmuDevice>();
            d->key = static_cast<void*>(dev);
            d->dev.AttachAddRef(dev);
            st.map.emplace(static_cast<void*>(dev), d);
        }
    }
    std::lock_guard<std::mutex> dlk(d->mu);
    if (d->tried) return d->ok ? d : nullptr;
    d->tried = true;
    if (!ops.createBuffer || !ops.createCommandSignature) return nullptr;
    HRESULT hr = E_FAIL;
    ID3D12Resource* rawScratch = nullptr;
    hr = ops.createBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, kScratchTotal, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COMMON, &rawScratch);
    d->scratch.Attach(rawScratch);
    if (FAILED(hr) || !d->scratch) {
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(scratch)",
                     std::string(), std::string(), 0, false, 0, false, "scratch_create_failed", false);
        return nullptr;
    }
    d->scratch->SetName(L"mesh_hybrid scratch");
    d->scratchVA = d->scratch->GetGPUVirtualAddress();
    ID3D12Resource* rawUpload = nullptr;
    hr = ops.createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, static_cast<UINT64>(kUploadSlots) * 16ull,
                          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &rawUpload);
    d->upload.Attach(rawUpload);
    if (FAILED(hr) || !d->upload) {
        d->upload.Reset();
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(upload)",
                     std::string(), std::string(), 0, false, 0, false, "upload_create_failed", false);
        return nullptr;
    }
    d->upload->SetName(L"mesh_hybrid upload dims");
    d->uploadVA = d->upload->GetGPUVirtualAddress();
    D3D12_RANGE none{0, 0};
    void* mapped = nullptr;
    hr = d->upload->Map(0, &none, &mapped);
    if (FAILED(hr) || !mapped) {
        d->upload.Reset();
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(upload_map)",
                     std::string(), std::string(), 0, false, 0, false, "upload_map_failed", false);
        return nullptr;
    }
    d->uploadPtr = static_cast<UINT*>(mapped);
    // M1: fence propia por dispositivo para saber que slots del upload ring
    // ya consumio la GPU antes de reutilizarlos.
    ID3D12Fence* rawFence = nullptr;
    hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rawFence));
    d->fence.Attach(rawFence);
    if (FAILED(hr) || !d->fence) {
        d->fence.Reset();
        d->uploadPtr = nullptr;
        if (d->upload) d->upload->Unmap(0, nullptr);
        d->upload.Reset();
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(fence)",
                     std::string(), std::string(), 0, false, 0, false, "fence_create_failed", false);
        return nullptr;
    }
    // Hito 5B: firmas internas para ExecuteIndirect emulado (patron MeshEmu).
    // dispatchSig: {DISPATCH} stride 12 (lanzar el CS con el record del juego).
    // drawIndexedSig: {DRAW_INDEXED} stride 20 (ejecutar los args escritos por el CS).
    D3D12_INDIRECT_ARGUMENT_DESC xa{};
    xa.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC xsd{};
    xsd.ByteStride = 12;
    xsd.NumArgumentDescs = 1;
    xsd.pArgumentDescs = &xa;
    xsd.NodeMask = 0;
    ID3D12CommandSignature* rawDispatchSig = nullptr;
    hr = ops.createCommandSignature(dev, &xsd, nullptr, IID_PPV_ARGS(&rawDispatchSig));
    d->dispatchSig.Attach(rawDispatchSig);
    if (FAILED(hr) || !d->dispatchSig) {
        d->dispatchSig.Reset();
        d->fence.Reset();
        d->uploadPtr = nullptr;
        if (d->upload) d->upload->Unmap(0, nullptr);
        d->upload.Reset();
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(dispatch_sig)",
                     std::string(), std::string(), 0, false, 0, false, "dispatch_sig_create_failed", false);
        return nullptr;
    }
    D3D12_INDIRECT_ARGUMENT_DESC da{};
    da.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    D3D12_COMMAND_SIGNATURE_DESC dsd{};
    dsd.ByteStride = static_cast<UINT>(sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));  // 20
    dsd.NumArgumentDescs = 1;
    dsd.pArgumentDescs = &da;
    dsd.NodeMask = 0;
    ID3D12CommandSignature* rawDrawSig = nullptr;
    hr = ops.createCommandSignature(dev, &dsd, nullptr, IID_PPV_ARGS(&rawDrawSig));
    d->drawIndexedSig.Attach(rawDrawSig);
    if (FAILED(hr) || !d->drawIndexedSig) {
        d->drawIndexedSig.Reset();
        d->dispatchSig.Reset();
        d->fence.Reset();
        d->uploadPtr = nullptr;
        if (d->upload) d->upload->Unmap(0, nullptr);
        d->upload.Reset();
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(draw_sig)",
                     std::string(), std::string(), 0, false, 0, false, "draw_sig_create_failed", false);
        return nullptr;
    }
    // M1: buffer de ceros (64 B upload) para CopyBufferRegion de 4 B al
    // contador indirecto compacted. Si falla, init fail-safe del dispositivo.
    {
        ID3D12Resource* rawZero = nullptr;
        hr = ops.createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, 64ull, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, &rawZero);
        d->zeroBlob.Attach(rawZero);
        bool zeroOk = false;
        if (SUCCEEDED(hr) && d->zeroBlob) {
            d->zeroBlob->SetName(L"mesh_hybrid zero4");
            D3D12_RANGE noneRange{0, 0};
            void* zmap = nullptr;
            hr = d->zeroBlob->Map(0, &noneRange, &zmap);
            if (SUCCEEDED(hr) && zmap) {
                std::memset(zmap, 0, 64);
                D3D12_RANGE wroteRange{0, 64};
                d->zeroBlob->Unmap(0, &wroteRange);
                zeroOk = true;
            }
        }
        if (!zeroOk) {
            d->zeroBlob.Reset();
            d->drawIndexedSig.Reset();
            d->dispatchSig.Reset();
            d->fence.Reset();
            d->uploadPtr = nullptr;
            if (d->upload) d->upload->Unmap(0, nullptr);
            d->upload.Reset();
            d->scratch.Reset();
            QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(zero_blob)",
                         std::string(), std::string(), 0, false, 0, false, "zero_blob_create_failed", false);
            return nullptr;
        }
    }
    d->slotPending.assign(kUploadSlots, 0ull);
    d->slotReservaId.assign(kUploadSlots, 0ull);
    d->reservaIdNext = 0;
    d->ok = true;
    return d;
}

// ---------------------------------------------------------------------------
// DispatchMesh
// ---------------------------------------------------------------------------
static std::shared_ptr<EmuDevice> FindEmuDevice(void* key) {
    if (!key) return nullptr;
    DevState& st = DevS();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.map.find(key);
    return it == st.map.end() ? nullptr : it->second;
}

void OnClReset(void* cl) noexcept {
    try {
        auto s = track::FindClState(cl);
        if (!s) return;
        if (s->emuUploadSlots.empty()) {
            s->emuDevice = nullptr;
            s->emuScratchRecorded = false;
            s->emuScratchStateAfter = D3D12_RESOURCE_STATE_COMMON;
            return;
        }
        auto d = FindEmuDevice(s->emuDevice);
        if (d) {
            // R5 fail-safe: si alguna ranura de esta CL sigue reservada
            // (UINT64_MAX) la CL nunca llego a ExecuteCommandLists y sus
            // transiciones grabadas se descartan con el Reset. Restaurar el
            // estado fisico confirmado del scratch para no emitir transiciones
            // desde un estado irreal en la siguiente grabacion.
            std::lock_guard<std::mutex> rl(d->recordMu);
            std::lock_guard<std::mutex> ul(d->uploadMu);
            bool unexecuted = false;
            uint32_t freed = 0;
            for (const auto& ref : s->emuUploadSlots) {
                // Solo liberar si el slot sigue reservado por ESTA reserva
                // (si otra CL lo re-reservo tras wrap, el token no coincide).
                if (ReleaseReservedUploadSlot(ref.slot, ref.reservaId, d->slotPending, d->slotReservaId)) {
                    unexecuted = true;
                    ++freed;
                }
            }
            if (unexecuted) {
                d->scratchState = d->committedScratchState;
                if (g_resyncLog.Allow()) {
                    Diag("info", "emu: Reset de CL con DispatchMesh grabado sin ejecutar; scratch resincronizado=1 "
                                 "slots_liberados=" + std::to_string(freed));
                }
            }
        }
        s->emuUploadSlots.clear();
        s->emuDevice = nullptr;
        s->emuScratchRecorded = false;
        s->emuScratchStateAfter = D3D12_RESOURCE_STATE_COMMON;
    } catch (...) {
    }
}

void HandleExecuteCommandLists(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists,
                               PFN_QueueExecuteCommandLists orig) noexcept {
    bool origCalled = false;
    try {
        std::vector<UploadSlotRef> slots;
        std::vector<std::shared_ptr<track::ClState>> emuStates;
        std::shared_ptr<EmuDevice> d;
        if (queue && lists && numLists) {
            for (UINT i = 0; i < numLists; ++i) {
                auto s = track::FindClState(lists[i]);
                if (!s || s->emuUploadSlots.empty()) continue;
                if (!d) d = FindEmuDevice(s->emuDevice);
                if (!d || s->emuDevice != d->key) continue;
                slots.insert(slots.end(), s->emuUploadSlots.begin(), s->emuUploadSlots.end());
                emuStates.push_back(s);
            }
        }
        if (!d || !d->fence || slots.empty()) {
            if (orig) orig(queue, numLists, lists);
            origCalled = true;
            return;
        }

        // R2/R5: serializa el par ExecuteCommandLists original + Signal por
        // dispositivo/cola para que el fence monotonico corresponda al orden
        // real de ejecucion; si otra cola distinta ejecuta CLs emuladas se
        // degrada a skip (sin compartir scratch/upload ring entre colas). La
        // deteccion es por ejecucion real: overlays (p.ej. RTSS) pueden crear
        // colas auxiliares en el mismo device que nunca ejecutan CLs emuladas.
        std::unique_lock<std::mutex> submitLk(d->submitMu);
        bool disabled = d->multiQueueDisabled.load(std::memory_order_acquire);
        void* expected = nullptr;
        if (!disabled) {
            if (!d->firstQueue.compare_exchange_strong(expected, static_cast<void*>(queue))) {
                if (expected != static_cast<void*>(queue)) {
                    d->multiQueueDisabled.store(true, std::memory_order_release);
                    disabled = true;
                }
            }
        }
        if (disabled) WarnMultiQueueOnce(*d);

        uint64_t signalValue = 0;
        bool willSignal = false;
        if (!disabled) {
            std::lock_guard<std::mutex> ul(d->uploadMu);
            signalValue = ++d->fenceNext;
            for (const auto& ref : slots) {
                (void)AssignUploadSlotExecution(ref.slot, ref.reservaId, signalValue, d->slotPending,
                                                d->slotReservaId);
            }
            willSignal = true;
        } else {
            // Multi-cola deshabilitado: no hay fence propio que asociar. Los
            // slots siguen reservados (UINT64_MAX) y se liberan de forma segura
            // en OnClReset por su token reservaId (no se pisa una reserva ajena).
            // Tampoco se confirma committedScratchState en esta llamada.
            if (g_multiQueueLog.Allow()) {
                Diag("warn", "emu: multi-cola deshabilitado; slots reservados se liberaran en Reset via ownerGen");
            }
        }
        if (!disabled) {
            std::lock_guard<std::mutex> rl(d->recordMu);
            for (const auto& s : emuStates) {
                if (s->emuScratchRecorded) d->committedScratchState = s->emuScratchStateAfter;
            }
        }
        origCalled = true;
        if (orig) orig(queue, numLists, lists);
        if (willSignal && d->fence && signalValue) {
            const HRESULT hr = queue->Signal(d->fence.Get(), signalValue);
            if (FAILED(hr) && g_multiQueueLog.Allow()) {
                char hrb[24];
                snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(hr));
                Diag("warn", std::string("emu: Signal de fence de upload fallo hr=") + hrb);
            }
        }
    } catch (...) {
        if (!origCalled && orig) {
            try {
                orig(queue, numLists, lists);
            } catch (...) {
            }
        }
    }
}

// Hito 5B: seleccion de variante (patron de root args + IB/VB, clave O(1),
// evidencia de index_size/UVI) compartida por DispatchMesh y ExecuteIndirect.
struct VariantSelection {
    bool validGroupMatch = false;
    bool indexEvidence = false;
    uint32_t inferredIndexSize = 0;
    bool indexMismatch = false;
    VariantChoice choice = VariantChoice::kNone;
};

static void EvaluateVariantSelection(const track::ClState& s, const EmuPso& e, VariantSelection& out) {
    out = VariantSelection{};
    // Patron de root args + IB/VB para la clave O(1) (sin leer GPU).
    DispatchPattern pat;
    pat.args.reserve(s.gfx.args.size());
    for (UINT i = 0; i < s.gfx.args.size(); ++i) {
        const track::RootArg& a = s.gfx.args[i];
        DispatchArgPattern ap;
        ap.index = i;
        switch (a.kind) {
        case track::RootArg::Cbv:
            ap.kind = DispatchArgPattern::kCbv;
            ap.value = a.value;
            break;
        case track::RootArg::Srv:
            ap.kind = DispatchArgPattern::kSrv;
            ap.value = a.value;
            break;
        case track::RootArg::Uav:
            ap.kind = DispatchArgPattern::kUav;
            ap.value = a.value;
            break;
        case track::RootArg::Table:
            ap.kind = DispatchArgPattern::kTable;
            ap.value = a.value;
            break;
        case track::RootArg::Consts:
            ap.kind = DispatchArgPattern::kConsts;
            ap.value = 0;
            ap.size = static_cast<uint32_t>(a.consts.size());
            ap.constHash = a.consts.empty()
                               ? 0ull
                               : mh::Fnv1a64(a.consts.data(), a.consts.size() * sizeof(UINT));
            break;
        default: continue;
        }
        pat.args.push_back(ap);
    }
    pat.hasIb = s.hasIb;
    pat.ibLocation = static_cast<uint64_t>(s.ib.BufferLocation);
    pat.ibSize = s.ib.SizeInBytes;
    pat.ibFormat = static_cast<uint32_t>(s.ib.Format);
    pat.vbs.reserve(s.vbs.size());
    for (const auto& pr : s.vbs) {
        DispatchVbPattern vp;
        vp.slot = pr.first;
        vp.location = static_cast<uint64_t>(pr.second.BufferLocation);
        vp.size = pr.second.SizeInBytes;
        vp.stride = pr.second.StrideInBytes;
        pat.vbs.push_back(vp);
    }
    std::sort(pat.vbs.begin(), pat.vbs.end(),
              [](const DispatchVbPattern& a, const DispatchVbPattern& b) { return a.slot < b.slot; });

    const uint64_t key = MakeDispatchKey(e.rootSigHash64, e.msHash64, pat);
    {
        KeyState& ks = KeyS();
        std::shared_lock<std::shared_mutex> lk(ks.mu);
        auto it = ks.map.find(key);
        if (it != ks.map.end()) {
            if (it->second.layoutHash == e.layoutHash &&
                (!e.hasEntry || it->second.meshGroupId == e.meshGroupId)) {
                out.validGroupMatch = it->second.meshGroupId != 0;
            }
        }
    }
    if (!out.validGroupMatch && e.hasEntry && e.meshGroupId != 0) {
        out.validGroupMatch = true;
        KeyState& ks = KeyS();
        std::unique_lock<std::shared_mutex> lk(ks.mu);
        if (!ks.map.count(key) && ks.map.size() >= 131072) ks.map.clear();
        ks.map[key] = DispatchGroupEntry{e.meshGroupId, e.layoutHash};
    }

    // M8: evidencia de index_size/UVI desde root constants (sample: b1[0]).
    // Sin evidencia no se promociona FAST (fail-safe); discrepancia con la
    // entrada => degradar a FALLBACK + log.
    if (e.rsInfo) {
        const std::vector<RsParamLayout>& params = e.rsInfo->params;
        const size_t lim = (std::min)(params.size(), s.gfx.args.size());
        for (size_t i = 0; i < lim; ++i) {
            if (params[i].type == static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) &&
                params[i].space == 0 && params[i].shaderRegister == 1 && params[i].numDwords >= 1) {
                const track::RootArg& a = s.gfx.args[i];
                if (a.kind == track::RootArg::Consts && !a.consts.empty()) {
                    const UINT val = a.consts[0];
                    if (val == 2 || val == 4) {
                        out.inferredIndexSize = val;
                        out.indexEvidence = true;
                        break;
                    }
                }
            }
        }
    }
    if (out.indexEvidence && e.hasEntry) {
        if (e.entryIndexSize != out.inferredIndexSize || e.entryUviSize != out.inferredIndexSize) {
            out.indexMismatch = true;
        }
    }
    const bool indexEvidenceOk = out.indexEvidence && !out.indexMismatch;
    out.choice = ChooseVariant(out.validGroupMatch && indexEvidenceOk, e.fast.available, e.fallback.available);
}

bool HandleDispatchMesh(ID3D12GraphicsCommandList6* self, UINT x, UINT y, UINT z, const EmuClOps& ops) noexcept {
    // Hito 5A: cache por ClState (estado + PSO + generacion EmuPso) para evitar
    // pattern/sort/FNV, locks de KeyS/PsoS, GetDevice y GetOrCreateEmuDevice en
    // el hot path. Se invalida al cambiar cualquier estado de la CL o registrarse
    // un EmuPso nuevo.
    struct DispatchCache {
        track::ClState* cl = nullptr;
        uint64_t clId = 0;
        uint64_t stateVer = 0;
        void* pso = nullptr;
        uint64_t psoGen = 0;
        EmuPso* e = nullptr;
        EmuDevice* d = nullptr;
        bool validGroupMatch = false;
        bool indexEvidence = false;
        uint32_t inferredIndexSize = 0;
        bool indexMismatch = false;
        VariantChoice choice = VariantChoice::kNone;
    };
    try {
        if (!self) return false;
        std::shared_ptr<track::ClState> s = track::GetClState(self);
        if (!s) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoPsoLog.Allow()) Diag("warn", "emu: DispatchMesh sin ClState; draw saltado");
            return false;
        }
        const uint64_t psoGenNow = g_emuPsoGen.load(std::memory_order_acquire);
        thread_local DispatchCache cache;
        const bool cacheHit = cache.cl == s.get() && cache.clId == s->id && cache.stateVer == s->stateVer &&
                              cache.pso == s->pso && cache.psoGen == psoGenNow && cache.e != nullptr;
        EmuPso* e = nullptr;
        if (cacheHit) {
            e = cache.e;
        } else {
            std::shared_ptr<EmuPso> found = FindEmuPso(s->pso);
            if (!found) {
                g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                if (g_skipNoPsoLog.Allow()) Diag("warn", "emu: DispatchMesh sobre PSO no emulado; draw saltado");
                return false;
            }
            e = found.get();
        }
        if (e->rejected || (!e->fast.available && !e->fallback.available)) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNotReadyLog.Allow())
                Diag("warn", "emu: DispatchMesh emulacion no lista (" +
                                 (e->buildNote.empty() ? std::string("no_variant") : e->buildNote) + "); draw saltado");
            return false;
        }
        if (!ops.resourceBarrier || !ops.setPipelineState || !ops.setComputeRootSignature ||
            !ops.setGraphicsRootSignature || !ops.setComputeRootDescriptorTable ||
            !ops.setGraphicsRootDescriptorTable || !ops.setComputeRoot32BitConstants ||
            !ops.setGraphicsRoot32BitConstants || !ops.setComputeRootConstantBufferView ||
            !ops.setGraphicsRootConstantBufferView || !ops.setComputeRootShaderResourceView ||
            !ops.setGraphicsRootShaderResourceView || !ops.setComputeRootUnorderedAccessView ||
            !ops.setGraphicsRootUnorderedAccessView || !ops.iasetIndexBuffer || !ops.iasetPrimitiveTopology ||
            !ops.dispatch || !ops.drawIndexedInstanced || !ops.executeIndirect) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNotReadyLog.Allow()) Diag("warn", "emu: EmuClOps incompleto; draw saltado");
            return false;
        }
        if (s->gfx.rs != e->gameRs) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipRsMismatchLog.Allow())
                Diag("warn", "emu: DispatchMesh root signature activa distinta a la del PSO; draw saltado");
            return false;
        }
        if (e->emuUav < 0 || e->emuSrv < 0 || e->emuArgs < 0 || e->emuOff < 0 || !e->computeRs || !e->gfxRs) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: indices/root signatures emu invalidos; draw saltado");
            return false;
        }

        EmuDevice* dp = nullptr;
        if (cacheHit && cache.d) {
            dp = cache.d;
        } else {
            ID3D12Device* rawDev = nullptr;
            if (FAILED(self->GetDevice(IID_PPV_ARGS(&rawDev))) || !rawDev) {
                if (rawDev) rawDev->Release();
                g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                if (g_skipDeviceLog.Allow()) Diag("warn", "emu: GetDevice fallo en DispatchMesh");
                return false;
            }
            // ops.createBuffer es el original (no hookeado); la referencia de dev se
            // conserva en EmuDevice. Si no se puede inicializar, saltar draw.
            // RAII: liberar la referencia AddRef de GetDevice tambien si
            // GetOrCreateEmuDevice lanza (p.ej. bad_alloc).
            std::shared_ptr<EmuDevice> d;
            {
                ComPtr<ID3D12Device> devGuard;
                devGuard.Attach(rawDev);
                d = GetOrCreateEmuDevice(devGuard.Get(), ops);
            }
            if (!d) {
                g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                if (g_skipDeviceLog.Allow()) Diag("warn", "emu: recursos emu no disponibles; draw saltado");
                return false;
            }
            dp = d.get();
        }

        // R5: serializa la grabacion emulada por dispositivo y degrada a skip si
        // se detecto mas de una cola directa/ExecuteCommandLists distinta.
        std::unique_lock<std::mutex> recordLock(dp->recordMu);
        if (dp->multiQueueDisabled.load(std::memory_order_acquire)) {
            WarnMultiQueueOnce(*dp);
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        bool validGroupMatch = false;
        bool indexEvidence = false;
        uint32_t inferredIndexSize = 0;
        bool indexMismatch = false;
        VariantChoice choice = VariantChoice::kNone;
        if (cacheHit) {
            validGroupMatch = cache.validGroupMatch;
            indexEvidence = cache.indexEvidence;
            inferredIndexSize = cache.inferredIndexSize;
            indexMismatch = cache.indexMismatch;
            choice = cache.choice;
        } else {
            VariantSelection sel;
            EvaluateVariantSelection(*s, *e, sel);
            validGroupMatch = sel.validGroupMatch;
            indexEvidence = sel.indexEvidence;
            inferredIndexSize = sel.inferredIndexSize;
            indexMismatch = sel.indexMismatch;
            choice = sel.choice;

            cache.cl = s.get();
            cache.clId = s->id;
            cache.stateVer = s->stateVer;
            cache.pso = s->pso;
            cache.psoGen = psoGenNow;
            cache.e = e;
            cache.d = dp;
            cache.validGroupMatch = validGroupMatch;
            cache.indexEvidence = indexEvidence;
            cache.inferredIndexSize = inferredIndexSize;
            cache.indexMismatch = indexMismatch;
            cache.choice = choice;
        }
        if (indexMismatch) {
            if (g_indexMismatchLog.Allow()) {
                Diag("warn", "emu: index_size/UVI por-draw " + std::to_string(inferredIndexSize) +
                                 " no coincide con registro index_size=" + std::to_string(e->entryIndexSize) +
                                 " uvi=" + std::to_string(e->entryUviSize) + "; se degrada a FALLBACK");
                const bool hm = e->hasEntry && e->meshGroupId != 0;
                QueueFailure(e->msHashHex, e->psHashHex, e->asHashHex, static_cast<int32_t>(E_INVALIDARG),
                             "DispatchMesh(index_size_mismatch)", e->layoutHashHex, e->rootSigHashHex,
                             e->entryFlags | static_cast<uint32_t>(registry::MregFlags::LAYOUT_MISMATCH), true,
                             e->meshGroupId, hm, "per_draw_index_size_mismatch");
            }
        } else if (!indexEvidence && g_indexEvidenceLog.Allow()) {
            Diag("warn", "emu: sin evidencia de index_size/UVI por-draw (root constants b1[0]); no se promociona FAST");
        }

        if (choice == VariantChoice::kNone) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: sin variante FAST/FALLBACK valida; draw saltado");
            return false;
        }
        const VariantInfo& v = (choice == VariantChoice::kFast) ? e->fast : e->fallback;
        if (!v.cs || !v.gfx || v.maxGroups == 0 || v.maxPrims == 0) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: variante seleccionada incompleta; draw saltado");
            return false;
        }
        // Hito 5B: la ruta compacted usa ExecuteIndirect(DRAW_INDEXED), que
        // requiere la firma interna del dispositivo.
        if (v.compacted && !dp->drawIndexedSig) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow())
                Diag("warn", "emu: variante compacted sin drawIndexedSig; draw saltado");
            return false;
        }

        uint32_t cx = 0, cy = 0, cz = 0;
        ComputeChunkDims(x, y, z, v.maxGroups, cx, cy, cz);
        if (cx == 0 || cy == 0 || cz == 0) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Fail-safe defensivo: DrawIndexedInstanced recibe IndexCountPerInstance
        // como UINT. Si el chunk maximo excediera 0xFFFFFFFF indices no se puede
        // emitir el draw; se rechaza antes de reservar slots del upload ring o
        // tocar el estado del scratch (asi no queda ningun recurso reservado y el
        // retorno false es coherente con HandleDispatchMesh). La ruta compacted
        // usa ExecuteIndirect (args por grupo escritos por el CS): no aplica.
        if (!v.compacted) {
            const uint64_t maxPrims3 = static_cast<uint64_t>(v.maxPrims) * 3ull;
            bool chunkTooLarge = (maxPrims3 == 0);
            if (!chunkTooLarge) {
                const uint64_t limit = 0xFFFFFFFFull / maxPrims3;
                chunkTooLarge = (static_cast<uint64_t>(cx) > limit / static_cast<uint64_t>(cy));
                if (!chunkTooLarge) {
                    const uint64_t xy = static_cast<uint64_t>(cx) * static_cast<uint64_t>(cy);
                    chunkTooLarge = (xy > limit / static_cast<uint64_t>(cz));
                }
            }
            if (chunkTooLarge) {
                g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                if (g_drawCountOverflowLog.Allow())
                    Diag("warn", "emu: DrawIndexedInstanced excede 0xFFFFFFFF indices en un chunk; draw saltado");
                return false;
            }
        }

        // M1: reservar slots del upload ring cuya fence ya completo (nunca se
        // pisa un slot pendiente). Si no hay suficientes, se trunca y se loguea.
        const uint64_t chunkFactors[3] = {(static_cast<uint64_t>(x) + cx - 1) / cx,
                                          (static_cast<uint64_t>(y) + cy - 1) / cy,
                                          (static_cast<uint64_t>(z) + cz - 1) / cz};
        uint64_t totalChunks = 1;
        for (uint64_t f : chunkFactors) {
            if (f == 0) {
                totalChunks = 0;
                break;
            }
            if (totalChunks > UINT64_MAX / f) {
                totalChunks = UINT64_MAX;
                break;
            }
            totalChunks *= f;
        }
        // Hito 5A: reserva O(nº chunks) en orden circular desde cursor, in-situ
        // en s->emuUploadSlots. Antes se escaneaban los 4096 slots y se copiaba
        // un vector de slots libres por dispatch. El truncado se calcula por
        // diferencia con totalChunks (equivalente a LimitChunksToUploadSlots).
        // La fence se consulta de forma perezosa: solo si aparece un slot con
        // pending != 0 (slot libre => pending == 0 => no hace falta leerla).
        const size_t oldSlotCount = s->emuUploadSlots.size();
        uint64_t acceptedChunks = 0;
        {
            std::lock_guard<std::mutex> ulk(dp->uploadMu);
            const bool ringReady = dp->slotPending.size() == kUploadSlots &&
                                   dp->slotReservaId.size() == kUploadSlots;
            if (ringReady && totalChunks > 0) {
                const uint64_t want = (totalChunks < static_cast<uint64_t>(kUploadSlots))
                                          ? totalChunks
                                          : static_cast<uint64_t>(kUploadSlots);
                const size_t need = oldSlotCount + static_cast<size_t>(want);
                if (s->emuUploadSlots.capacity() < need) s->emuUploadSlots.reserve(need);
            }
            uint32_t idx = dp->cursor;
            uint32_t examined = 0;
            uint64_t completed = 0;
            bool completedFresh = false;
            while (ringReady && acceptedChunks < totalChunks && examined < kUploadSlots) {
                ++examined;
                const uint32_t slot = idx;
                idx = (slot + 1u) % kUploadSlots;
                const uint64_t pending = dp->slotPending[slot];
                if (pending != 0ull) {
                    if (!completedFresh) {
                        completed = dp->fence ? dp->fence->GetCompletedValue() : 0ull;
                        completedFresh = true;
                    }
                    if (!UploadSlotFreeForReserve(pending, completed)) continue;
                }
                const uint64_t rid = NextUploadReservationId(dp->reservaIdNext);
                ReserveUploadSlot(slot, rid, dp->slotPending, dp->slotReservaId);
                dp->cursor = (slot + 1u) % kUploadSlots;
                s->emuUploadSlots.push_back(UploadSlotRef{slot, rid});
                ++acceptedChunks;
            }
            if (acceptedChunks < totalChunks && g_uploadFullLog.Allow()) {
                const UploadChunkBudget budget =
                    LimitChunksToUploadSlots(totalChunks, static_cast<uint32_t>(acceptedChunks));
                Diag("warn", "emu: upload ring lleno; chunks=" + std::to_string(totalChunks) + " procesados=" +
                                 std::to_string(budget.accepted) + " (resto omitido, sin corromper slots)");
            }
        }
        if (acceptedChunks == 0) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_uploadFullLog.Allow()) Diag("warn", "emu: upload ring sin slots libres; draw saltado");
            return false;
        }
        s->emuDevice = dp->key;  // clave ID3D12Device* (misma que DevState::map)

        if (g_dispatchVariantLog.Allow()) {
            uint64_t groups = 1;
            for (uint64_t f : {static_cast<uint64_t>(x), static_cast<uint64_t>(y), static_cast<uint64_t>(z)}) {
                if (f == 0) {
                    groups = 0;
                    break;
                }
                if (groups > UINT64_MAX / f) {
                    groups = UINT64_MAX;
                    break;
                }
                groups *= f;
            }
            Diag("info", std::string("emu: DispatchMesh emulado variant=") +
                             (choice == VariantChoice::kFast ? "FAST" : "FALLBACK") +
                             " groups=" + std::to_string(groups) + " chunks=" + std::to_string(totalChunks) +
                             " chunks_used=" + std::to_string(acceptedChunks) +
                             " max_verts=" + std::to_string(v.maxVerts) +
                             " max_prims=" + std::to_string(v.maxPrims) +
                             " inferred_index_size=" + std::to_string(indexEvidence ? inferredIndexSize : 0) +
                             " compacted=" + (v.compacted ? "1" : "0") +
                             " index_r16=" + (v.indexR16 ? "1" : "0") +
                             " idx_size=" + std::to_string(v.indexSize) +
                             " mesh_group_id=" + std::to_string(e->meshGroupId));
        }

        ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(self);
        ID3D12Resource* scratchRes = dp->scratch.Get();
        const D3D12_GPU_VIRTUAL_ADDRESS scratchVA = dp->scratchVA;
        // C3/R5: estado del scratch a nivel de dispositivo; recordLock (tomado
        // arriba) serializa toda la grabacion de DispatchMesh emulado.
        D3D12_RESOURCE_STATES& scratchState = dp->scratchState;
        (void)kDrawArgsOffset;

        // Hito 5A: binds invariantes entre chunks (root signatures, root args del
        // juego, emu UAV/SRV de scratch, topologia e IB constante) se emiten una
        // sola vez por DispatchMesh; por chunk solo cambian PSO, dimsVA y offset.
        ops.setComputeRootSignature(cl, e->computeRs);
        BindRootArgsImpl(cl, ops, s->gfx, false);
        ops.setComputeRootUnorderedAccessView(cl, static_cast<UINT>(e->emuUav), scratchVA);
        ops.setGraphicsRootSignature(cl, e->gfxRs);
        BindRootArgsImpl(cl, ops, s->gfx, true);
        ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuSrv), scratchVA);
        ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        // El conversor escribe cada chunk en el bloque local de indices desde
        // scratch+0 (group ids locales 0..n-1); chunk_group_base = 0 siempre.
        // Hito 5B: FAST compacted R16 usa indices de 16 bits en scratch (el
        // index_size de ENTRADA del asset sigue siendo 4 para la evidencia b1[0]).
        D3D12_INDEX_BUFFER_VIEW ibv{};
        ibv.BufferLocation = scratchVA;
        ibv.SizeInBytes = v.idxRegion;
        ibv.Format = v.indexR16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
        ops.iasetIndexBuffer(cl, &ibv);

        bool drawOmitted = false;
        size_t chunkIndex = 0;
        const size_t acceptedSlots = static_cast<size_t>(acceptedChunks);
        for (UINT oz = 0; oz < z && chunkIndex < acceptedSlots && !drawOmitted; oz += cz) {
            for (UINT oy = 0; oy < y && chunkIndex < acceptedSlots && !drawOmitted; oy += cy) {
                for (UINT ox = 0; ox < x && chunkIndex < acceptedSlots && !drawOmitted; ox += cx) {
                    const UINT nx = (std::min)(cx, x - ox);
                    const UINT ny = (std::min)(cy, y - oy);
                    const UINT nz = (std::min)(cz, z - oz);
                    const uint32_t slot = s->emuUploadSlots[oldSlotCount + chunkIndex++].slot;
                    UINT* dims = dp->uploadPtr + static_cast<size_t>(slot) * 4;
                    dims[0] = nx;
                    dims[1] = ny;
                    dims[2] = nz;
                    dims[3] = 0;
                    const D3D12_GPU_VIRTUAL_ADDRESS dimsVA =
                        dp->uploadVA + static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(slot) * 16ull;

                    // (a) scratch -> UAV: mismo patron que MeshEmu::ToStates; la
                    // transicion ya sincroniza el acceso previo, el UAV barrier
                    // solo hace falta si el recurso ya estaba en UAV (UAV->UAV).
                    const D3D12_RESOURCE_STATES prev = scratchState;
                    if (prev != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                        const D3D12_RESOURCE_BARRIER tb =
                            MakeTransition(scratchRes, prev,
                                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        ops.resourceBarrier(cl, 1, &tb);
                        scratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    } else {
                        const D3D12_RESOURCE_BARRIER ub = MakeUavBarrier(scratchRes);
                        ops.resourceBarrier(cl, 1, &ub);
                    }

                    // (b) CS PSO + emu args/offset + dispatch (RS/root args/UAV hoist)
                    ops.setPipelineState(cl, v.cs.Get());
                    ops.setComputeRootShaderResourceView(cl, static_cast<UINT>(e->emuArgs), dimsVA);
                    const UINT off[3] = {ox, oy, oz};
                    ops.setComputeRoot32BitConstants(cl, static_cast<UINT>(e->emuOff), kEmuOffDwords, off, 0);
                    ops.dispatch(cl, nx, ny, nz);

                    // (c+d) scratch -> INDEX_BUFFER|NON_PIXEL_SHADER_RESOURCE|INDIRECT_ARGUMENT|COPY_SOURCE
                    // (ToStates): la transicion es un barrier completo del recurso y
                    // publica las escrituras UAV del dispatch para el draw, por lo
                    // que no se emite un UAV barrier extra (igual que MeshEmu).
                    {
                        const D3D12_RESOURCE_BARRIER tb =
                            MakeTransition(scratchRes,
                                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kScratchRead);
                        ops.resourceBarrier(cl, 1, &tb);
                        scratchState = kScratchRead;
                    }

                    // (e) gfx PSO + emu args/offset + draw (RS/args/SRV/IB/topo hoist)
                    ops.setPipelineState(cl, v.gfx.Get());
                    ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuArgs), dimsVA);
                    ops.setGraphicsRoot32BitConstants(cl, static_cast<UINT>(e->emuOff), kEmuOffDwords, off, 0);
                    const uint64_t groups = static_cast<uint64_t>(nx) * ny * nz;
                    if (v.compacted) {
                        // Hito 5B: el CS escribio por grupo g_local el
                        // DrawIndexedInstanced en kDrawArgsOffset + g_local*20.
                        // chunkGroups = grupos del chunk (<= maxGroups <= 3264).
                        ops.executeIndirect(cl, dp->drawIndexedSig.Get(), static_cast<UINT>(groups), scratchRes,
                                            kDrawArgsOffset, nullptr, 0);
                    } else {
                        const uint64_t drawCount = groups * v.maxPrims * 3ull;
                        if (drawCount == 0 || drawCount > 0xFFFFFFFFull) {
                            // Defensivo (el chequeo previo ya acota el chunk maximo):
                            // no emitir un draw truncado; se corta el loop, se restaura
                            // el estado y se devuelve false sin contar como emulado.
                            drawOmitted = true;
                            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                            if (g_drawCountOverflowLog.Allow())
                                Diag("warn",
                                     "emu: drawCount fuera de rango en chunk; draw omitido (fail-safe)");
                            break;
                        }
                        ops.drawIndexedInstanced(cl, static_cast<UINT>(drawCount), 1, 0, 0, 0);
                    }
                }
            }
        }

        s->emuScratchRecorded = true;
        s->emuScratchStateAfter = scratchState;

        // (f) M7: restaurar estado completo del juego.
        if (s->pso) ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(s->pso));
        if (s->gfx.rs) {
            ops.setGraphicsRootSignature(cl, static_cast<ID3D12RootSignature*>(s->gfx.rs));
            BindRootArgsImpl(cl, ops, s->gfx, true);
        } else {
            ops.setGraphicsRootSignature(cl, nullptr);
        }
        if (s->hasIb)
            ops.iasetIndexBuffer(cl, &s->ib);
        else
            ops.iasetIndexBuffer(cl, nullptr);
        ops.iasetPrimitiveTopology(cl, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(s->topo));
        if (s->cmp.rs) {
            ops.setComputeRootSignature(cl, static_cast<ID3D12RootSignature*>(s->cmp.rs));
            BindRootArgsImpl(cl, ops, s->cmp, false);
        } else {
            // El sample no usa compute: limpiar la root signature compute y sus
            // root args para no dejar los graficos replicados en compute.
            ops.setComputeRootSignature(cl, nullptr);
        }
        if (drawOmitted) return false;
        g_emulatedDispatches.fetch_add(1, std::memory_order_relaxed);
        return true;
    } catch (...) {
        g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
        if (g_skipNoPsoLog.Allow()) Diag("warn", "emu: excepcion en DispatchMesh; draw saltado");
        return false;
    }
}

bool HandleExecuteIndirectMesh(ID3D12GraphicsCommandList6* self, void* sig, UINT maxCount, ID3D12Resource* args,
                               UINT64 argsOff, ID3D12Resource* countBuf, UINT64 countOff,
                               const EmuClOps& ops) noexcept {
    auto skip = [](const char* why) -> bool {
        g_skippedIndirect.fetch_add(1, std::memory_order_relaxed);
        if (g_indirectSkipLog.Allow()) {
            Diag("warn", std::string("emu: ExecuteIndirect(DISPATCH_MESH) omitido (") + (why ? why : "?") +
                             "); draw saltado");
        }
        return false;
    };
    try {
        if (!self) return skip("self nulo");
        uint32_t stride = 0;
        bool simple = false;
        if (!GetMeshCommandSignatureInfo(sig, &stride, &simple)) return skip("firma no mesh");
        if (!simple || stride != 12) return skip("firma no simple (1 arg DISPATCH_MESH stride 12)");
        if (countBuf != nullptr) return skip("count buffer no soportado");
        if (maxCount == 0 || maxCount > 64) return skip("maxCount fuera de [1,64]");
        if (!args) return skip("argument buffer nulo");
        (void)countOff;
        if (!ops.resourceBarrier || !ops.setPipelineState || !ops.setComputeRootSignature ||
            !ops.setGraphicsRootSignature || !ops.setComputeRootDescriptorTable ||
            !ops.setGraphicsRootDescriptorTable || !ops.setComputeRoot32BitConstants ||
            !ops.setGraphicsRoot32BitConstants || !ops.setComputeRootConstantBufferView ||
            !ops.setGraphicsRootConstantBufferView || !ops.setComputeRootShaderResourceView ||
            !ops.setGraphicsRootShaderResourceView || !ops.setComputeRootUnorderedAccessView ||
            !ops.setGraphicsRootUnorderedAccessView || !ops.iasetIndexBuffer || !ops.iasetPrimitiveTopology ||
            !ops.executeIndirect) {
            return skip("EmuClOps incompleto");
        }
        std::shared_ptr<track::ClState> s = track::GetClState(self);
        if (!s) return skip("sin ClState");
        std::shared_ptr<EmuPso> found = FindEmuPso(s->pso);
        if (!found) return skip("PSO no emulado");
        EmuPso* e = found.get();
        if (e->rejected || (!e->fast.available && !e->fallback.available)) return skip("emulacion no lista");
        if (s->gfx.rs != e->gameRs) return skip("root signature activa distinta a la del PSO");
        if (e->emuUav < 0 || e->emuSrv < 0 || e->emuArgs < 0 || e->emuOff < 0 || !e->computeRs || !e->gfxRs)
            return skip("indices/root signatures emu invalidos");

        ID3D12Device* rawDev = nullptr;
        if (FAILED(self->GetDevice(IID_PPV_ARGS(&rawDev))) || !rawDev) {
            if (rawDev) rawDev->Release();
            return skip("GetDevice fallo");
        }
        // RAII: liberar la referencia AddRef de GetDevice tambien si
        // GetOrCreateEmuDevice lanza (p.ej. bad_alloc).
        std::shared_ptr<EmuDevice> d;
        {
            ComPtr<ID3D12Device> devGuard;
            devGuard.Attach(rawDev);
            d = GetOrCreateEmuDevice(devGuard.Get(), ops);
        }
        if (!d) return skip("recursos emu no disponibles");
        EmuDevice* dp = d.get();
        std::unique_lock<std::mutex> recordLock(dp->recordMu);
        if (dp->multiQueueDisabled.load(std::memory_order_acquire)) {
            WarnMultiQueueOnce(*dp);
            return skip("multi-cola deshabilitado");
        }
        if (!dp->dispatchSig || !dp->drawIndexedSig) return skip("command signatures internas no listas");

        VariantSelection sel;
        EvaluateVariantSelection(*s, *e, sel);
        if (sel.indexMismatch) {
            if (g_indexMismatchLog.Allow()) {
                Diag("warn", "emu: index_size/UVI por-draw " + std::to_string(sel.inferredIndexSize) +
                                 " no coincide con registro index_size=" + std::to_string(e->entryIndexSize) +
                                 " uvi=" + std::to_string(e->entryUviSize) + "; se degrada a FALLBACK");
                const bool hm = e->hasEntry && e->meshGroupId != 0;
                QueueFailure(e->msHashHex, e->psHashHex, e->asHashHex, static_cast<int32_t>(E_INVALIDARG),
                             "ExecuteIndirect(index_size_mismatch)", e->layoutHashHex, e->rootSigHashHex,
                             e->entryFlags | static_cast<uint32_t>(registry::MregFlags::LAYOUT_MISMATCH), true,
                             e->meshGroupId, hm, "per_draw_index_size_mismatch");
            }
        } else if (!sel.indexEvidence && g_indexEvidenceLog.Allow()) {
            Diag("warn", "emu: sin evidencia de index_size/UVI por-draw (root constants b1[0]); no se promociona FAST");
        }
        if (sel.choice == VariantChoice::kNone) return skip("sin variante FAST/FALLBACK valida");
        const VariantInfo& v = (sel.choice == VariantChoice::kFast) ? e->fast : e->fallback;
        if (!v.cs || !v.gfx || v.maxGroups == 0 || v.maxPrims == 0) return skip("variante seleccionada incompleta");
        if (!dp->zeroBlob || !ops.copyBufferRegion)
            return skip("zeroBlob/copyBufferRegion no disponibles");

        // R5/M1: el indirecto no usa dims CPU-side del upload ring, pero reserva
        // 1 slot para que ExecuteCommandLists confirme committedScratchState y
        // OnClReset pueda resincronizar el scratch si la CL se resetea sin ejecutar.
        s->emuDevice = dp->key;
        {
            std::lock_guard<std::mutex> ulk(dp->uploadMu);
            const bool ringReady = dp->slotPending.size() == kUploadSlots &&
                                   dp->slotReservaId.size() == kUploadSlots;
            if (!ringReady) return skip("upload ring no inicializado");
            uint32_t idx = dp->cursor;
            uint64_t completed = 0;
            bool completedFresh = false;
            bool reserved = false;
            for (uint32_t examined = 0; examined < kUploadSlots; ++examined) {
                const uint32_t slot = idx;
                idx = (slot + 1u) % kUploadSlots;
                const uint64_t pending = dp->slotPending[slot];
                if (pending != 0ull) {
                    if (!completedFresh) {
                        completed = dp->fence ? dp->fence->GetCompletedValue() : 0ull;
                        completedFresh = true;
                    }
                    if (!UploadSlotFreeForReserve(pending, completed)) continue;
                }
                const uint64_t rid = NextUploadReservationId(dp->reservaIdNext);
                ReserveUploadSlot(slot, rid, dp->slotPending, dp->slotReservaId);
                dp->cursor = (slot + 1u) % kUploadSlots;
                try {
                    s->emuUploadSlots.push_back(UploadSlotRef{slot, rid});
                } catch (...) {
                    ReleaseReservedUploadSlot(slot, rid, dp->slotPending, dp->slotReservaId);
                    return skip("reserva de slot fallo");
                }
                reserved = true;
                break;
            }
            if (!reserved) return skip("upload ring lleno");
        }

        ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(self);
        ID3D12Resource* scratchRes = dp->scratch.Get();
        const D3D12_GPU_VIRTUAL_ADDRESS scratchVA = dp->scratchVA;
        D3D12_RESOURCE_STATES& scratchState = dp->scratchState;
        const D3D12_GPU_VIRTUAL_ADDRESS argsVA = args->GetGPUVirtualAddress();

        // Binds invariantes del lote: root signatures, root args del juego,
        // UAV/SRV de scratch, topologia e IB con el formato del indice de salida.
        ops.setComputeRootSignature(cl, e->computeRs);
        BindRootArgsImpl(cl, ops, s->gfx, false);
        ops.setComputeRootUnorderedAccessView(cl, static_cast<UINT>(e->emuUav), scratchVA);
        ops.setGraphicsRootSignature(cl, e->gfxRs);
        BindRootArgsImpl(cl, ops, s->gfx, true);
        ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuSrv), scratchVA);
        ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        D3D12_INDEX_BUFFER_VIEW ibv{};
        ibv.BufferLocation = scratchVA;
        ibv.SizeInBytes = v.idxRegion;
        ibv.Format = v.indexR16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
        ops.iasetIndexBuffer(cl, &ibv);
        const UINT zeroOff[3] = {0, 0, 0};

        for (UINT k = 0; k < maxCount; ++k) {
            const D3D12_GPU_VIRTUAL_ADDRESS argsVAk =
                argsVA + argsOff + static_cast<uint64_t>(k) * static_cast<uint64_t>(stride);
            const UINT64 offk = argsOff + static_cast<uint64_t>(k) * static_cast<uint64_t>(stride);

            // M1/M2 (auditoria): el CS solo escribe args/count si el record del
            // juego tiene x*y*z > 0. Si alguna dimension es 0, D3D12 no invoca
            // el CS: en compacted el contador kIndirectCountOffset conservaria
            // un valor anterior (dibujando grupos obsoletos) y en no-compacted
            // el record da count=x>0 aunque y==0 o z==0 (dibujando el DrawIndexed
            // obsoleto de kDrawArgsOffset). Reset GPU-side a 0 de
            // IndexCountPerInstance (primer u32 en kDrawArgsOffset) y, en
            // compacted, del contador de grupos, antes de cada CS.
            if (scratchState != D3D12_RESOURCE_STATE_COPY_DEST) {
                const D3D12_RESOURCE_BARRIER tb =
                    MakeTransition(scratchRes, scratchState, D3D12_RESOURCE_STATE_COPY_DEST);
                ops.resourceBarrier(cl, 1, &tb);
                scratchState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            ops.copyBufferRegion(cl, scratchRes, kDrawArgsOffset, dp->zeroBlob.Get(), 0, 4);
            if (v.compacted) {
                ops.copyBufferRegion(cl, scratchRes, kIndirectCountOffset, dp->zeroBlob.Get(), 0, 4);
            }

            // (a) scratch -> UAV; CS via ExecuteIndirect({DISPATCH}) sobre el
            // record del juego en argsVAk (sus {x,y,z} son tambien las dims del CS).
            {
                const D3D12_RESOURCE_STATES prev = scratchState;
                if (prev != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    const D3D12_RESOURCE_BARRIER tb =
                        MakeTransition(scratchRes, prev, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    ops.resourceBarrier(cl, 1, &tb);
                    scratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                } else {
                    const D3D12_RESOURCE_BARRIER ub = MakeUavBarrier(scratchRes);
                    ops.resourceBarrier(cl, 1, &ub);
                }
            }
            ops.setPipelineState(cl, v.cs.Get());
            ops.setComputeRootShaderResourceView(cl, static_cast<UINT>(e->emuArgs), argsVAk);
            ops.setComputeRoot32BitConstants(cl, static_cast<UINT>(e->emuOff), kEmuOffDwords, zeroOff, 0);
            ops.executeIndirect(cl, dp->dispatchSig.Get(), 1, args, offk, nullptr, 0);

            // (b) scratch -> kScratchRead; draw via ExecuteIndirect({DRAW_INDEXED}).
            {
                const D3D12_RESOURCE_BARRIER tb =
                    MakeTransition(scratchRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kScratchRead);
                ops.resourceBarrier(cl, 1, &tb);
                scratchState = kScratchRead;
            }
            ops.setPipelineState(cl, v.gfx.Get());
            ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuArgs), argsVAk);
            ops.setGraphicsRoot32BitConstants(cl, static_cast<UINT>(e->emuOff), kEmuOffDwords, zeroOff, 0);
            if (v.compacted) {
                // Hito 5B: args por grupo en kDrawArgsOffset + count GPU-side
                // (u32 min(total_groups,max_groups)) en kIndirectCountOffset,
                // reservado en los ultimos 16B de la region de 64KiB. Mismo
                // recurso scratch como argument y count buffer (si el debug
                // layer lo rechazara, la region reservada permite mover el
                // count a otro recurso/offset sin cambiar el contrato del CS).
                ops.executeIndirect(cl, dp->drawIndexedSig.Get(), static_cast<UINT>(kMaxFastGroups), scratchRes,
                                    kDrawArgsOffset, scratchRes, kIndirectCountOffset);
            } else {
                // Patron MeshEmu: el CS dejo un unico DrawIndexed en
                // kDrawArgsOffset; el record del juego es count buffer -> x==0
                // no dibuja, x>=1 dibuja 1 comando.
                ops.executeIndirect(cl, dp->drawIndexedSig.Get(), 1, scratchRes, kDrawArgsOffset, args, offk);
            }
            g_emulatedIndirect.fetch_add(1, std::memory_order_relaxed);
            if (g_indirectEmuLog.Allow()) {
                Diag("info", std::string("ExecuteIndirect(DISPATCH_MESH) emulado k=") + std::to_string(k) +
                                 " variant=" + (sel.choice == VariantChoice::kFast ? "FAST" : "FALLBACK") +
                                 " compacted=" + (v.compacted ? "1" : "0") +
                                 " index_r16=" + (v.indexR16 ? "1" : "0") +
                                 " maxCount=" + std::to_string(maxCount));
            }
        }

        s->emuScratchRecorded = true;
        s->emuScratchStateAfter = scratchState;

        // (c) M7: restaurar estado completo del juego (igual que DispatchMesh).
        if (s->pso) ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(s->pso));
        if (s->gfx.rs) {
            ops.setGraphicsRootSignature(cl, static_cast<ID3D12RootSignature*>(s->gfx.rs));
            BindRootArgsImpl(cl, ops, s->gfx, true);
        } else {
            ops.setGraphicsRootSignature(cl, nullptr);
        }
        if (s->hasIb)
            ops.iasetIndexBuffer(cl, &s->ib);
        else
            ops.iasetIndexBuffer(cl, nullptr);
        ops.iasetPrimitiveTopology(cl, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(s->topo));
        if (s->cmp.rs) {
            ops.setComputeRootSignature(cl, static_cast<ID3D12RootSignature*>(s->cmp.rs));
            BindRootArgsImpl(cl, ops, s->cmp, false);
        } else {
            // El sample no usa compute: limpiar la root signature compute y sus
            // root args para no dejar los graficos replicados en compute.
            ops.setComputeRootSignature(cl, nullptr);
        }
        return true;
    } catch (...) {
        g_skippedIndirect.fetch_add(1, std::memory_order_relaxed);
        if (g_indirectSkipLog.Allow())
            Diag("warn", "emu: excepcion en ExecuteIndirect(DISPATCH_MESH); draw saltado");
        return false;
    }
}

}  // namespace mh::emu
