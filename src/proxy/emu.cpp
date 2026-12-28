#include "emu.h"

#include <windows.h>
#include <d3d12sdklayers.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "emu_logic.h"
#include "log.h"
#include "mesh_registry.h"
#include "meta_index.h"
#include "ms_meta.h"
#include "pipeline_lib_cache.h"
#include "pso_cache.h"
#include "pso_cache_identity.h"
#include "registry_loader.h"
#include "sha256.h"
#include "stream.h"
#include "topo_cache.h"
#include "track.h"

#ifdef MESH_HYBRID_WITH_DXIL
#include "dxil_converter.h"
#include "ps_sanitize.h"
#include "static_topo.h"
#if defined(MESH_HYBRID_WITH_DXC)
#include "dxc_com.h"
#endif
#endif

namespace mh::emu {

// ---------------------------------------------------------------------------
// Hotfix v0.10.6 (paridad Rust v0.10.7): trazas opt-in de root signature /
// bindings (MESH_HYBRID_TRACE_ROOTS=1). Apagado: una carga atomica + rama.
// ---------------------------------------------------------------------------
namespace {

std::atomic<int> g_traceRootsState{0};  // 0 = sin resolver, 1 = off, 2 = on
std::mutex g_traceRootsMu;

bool ParseTraceRootsEnvValue(const char* raw) noexcept {
    if (!raw) return false;
    const char* b = raw;
    const char* e = raw + std::strlen(raw);
    while (b < e && (*b == ' ' || *b == '\t' || *b == '\r' || *b == '\n')) ++b;
    while (e > b && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) --e;
    const size_t n = static_cast<size_t>(e - b);
    if (n == 1 && b[0] == '1') return true;
    if (n == 4 && (b[0] == 't' || b[0] == 'T') && (b[1] == 'r' || b[1] == 'R') &&
        (b[2] == 'u' || b[2] == 'U') && (b[3] == 'e' || b[3] == 'E')) {
        return true;
    }
    return false;
}

std::string JsonEscapeSimple(const char* s) {
    std::string out;
    if (!s) return out;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
        const unsigned char c = *p;
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20 || c == 0x7f)
                out.push_back(' ');
            else
                out.push_back(static_cast<char>(c));
            break;
        }
    }
    return out;
}

void TraceRootsWriteLine(const std::string& line) noexcept {
    if (!TraceRootsEnabled()) return;
    try {
        // Writer persistente de log.h (abre una vez por logDir, write+flush
        // por linea); sin CreateFileW/mkdir por linea.
        (void)mh::WriteCaptureLine(line);
    } catch (...) {
    }
}

}  // namespace

bool TraceRootsEnabled() noexcept {
    int s = g_traceRootsState.load(std::memory_order_acquire);
    if (s != 0) return s == 2;
    try {
        std::lock_guard<std::mutex> lk(g_traceRootsMu);
        s = g_traceRootsState.load(std::memory_order_relaxed);
        if (s == 0) {
            char v[64]{};
            const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_TRACE_ROOTS", v, static_cast<DWORD>(sizeof v));
            bool on = false;
            if (n > 0 && static_cast<size_t>(n) < sizeof v) {
                v[n] = '\0';
                on = ParseTraceRootsEnvValue(v);
            }
            s = on ? 2 : 1;
            g_traceRootsState.store(s, std::memory_order_release);
        }
        return s == 2;
    } catch (...) {
        return false;
    }
}

void ResetTraceRootsStateForTest() noexcept {
    try {
        std::lock_guard<std::mutex> lk(g_traceRootsMu);
        g_traceRootsState.store(0, std::memory_order_release);
    } catch (...) {
    }
}

void TraceRootsEvent(const char* event, const std::string& detail) noexcept {
    if (!TraceRootsEnabled() || !event) return;
    try {
        const std::string e = JsonEscapeSimple(event);
        const std::string d = JsonEscapeSimple(detail.c_str());
        std::string line;
        line.reserve(64 + e.size() + d.size());
        line += "{\"type\":\"roots_trace\",\"event\":\"";
        line += e;
        line += "\",\"detail\":\"";
        line += d;
        line += "\"}\n";
        TraceRootsWriteLine(line);
    } catch (...) {
    }
}

void TraceClRsEvent(uintptr_t cl, const char* event, bool graphics, uintptr_t rs) noexcept {
    if (!TraceRootsEnabled()) return;
    try {
        char detail[128];
        const int n = std::snprintf(detail, sizeof detail, "cl=0x%llx graphics=%d rs=0x%llx",
                                    static_cast<unsigned long long>(cl), graphics ? 1 : 0,
                                    static_cast<unsigned long long>(rs));
        if (n <= 0 || n >= static_cast<int>(sizeof detail)) return;
        TraceRootsEvent(event, std::string(detail, static_cast<size_t>(n)));
    } catch (...) {
    }
}

void TraceHostRootParam(bool graphics, UINT idx, const char* kind, uintptr_t cl) noexcept {
    if (!TraceRootsEnabled()) return;
    try {
        char detail[192];
        const int n = std::snprintf(detail, sizeof detail, "cl=0x%llx graphics=%d root_param=%u kind=%s",
                                    static_cast<unsigned long long>(cl), graphics ? 1 : 0,
                                    static_cast<unsigned>(idx), kind ? kind : "");
        if (n <= 0 || n >= static_cast<int>(sizeof detail)) return;
        TraceRootsEvent("host_root_param", std::string(detail, static_cast<size_t>(n)));
    } catch (...) {
    }
}

void TraceRootParam(uintptr_t cl, bool graphics, UINT idx, uint32_t value, const char* kind) noexcept {
    if (!TraceRootsEnabled()) return;
    try {
        char detail[224];
        const int n = std::snprintf(detail, sizeof detail,
                                    "cl=0x%llx graphics=%d root_param=%u value=0x%x kind=%s",
                                    static_cast<unsigned long long>(cl), graphics ? 1 : 0,
                                    static_cast<unsigned>(idx), static_cast<unsigned>(value),
                                    kind ? kind : "");
        if (n <= 0 || n >= static_cast<int>(sizeof detail)) return;
        TraceRootsEvent("host_root_param", std::string(detail, static_cast<size_t>(n)));
    } catch (...) {
    }
}

// Verificacion de constantes contra d3d12.h (SDK 10.0.26100).
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) == 0x1u,
              "ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT == 0x1");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS) == 0x2u,
              "DENY_VERTEX_SHADER_ROOT_ACCESS == 0x2");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS) == 0x4u,
              "DENY_HULL_SHADER_ROOT_ACCESS == 0x4");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS) == 0x8u,
              "DENY_DOMAIN_SHADER_ROOT_ACCESS == 0x8");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS) == 0x10u,
              "DENY_GEOMETRY_SHADER_ROOT_ACCESS == 0x10");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS) == 0x20u,
              "DENY_PIXEL_SHADER_ROOT_ACCESS == 0x20");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT) == 0x40u,
              "ALLOW_STREAM_OUTPUT == 0x40");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS) == 0x100u,
              "DENY_AMPLIFICATION_SHADER_ROOT_ACCESS == 0x100");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS) == 0x200u,
              "DENY_MESH_SHADER_ROOT_ACCESS == 0x200");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) == 0x400u,
              "CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED == 0x400");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) == 0x800u,
              "SAMPLER_HEAP_DIRECTLY_INDEXED == 0x800");

uint32_t GfxRootSignatureFlags(uint32_t orig) noexcept {
    constexpr uint32_t kDenyAny =
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS) |
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS) |
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS) |
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS) |
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS) |
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS) |
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS);
    constexpr uint32_t kKept =
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT) |
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) |
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);
    constexpr uint32_t kAllowIa =
        static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    return ((orig & ~kDenyAny) & kKept) | kAllowIa;
}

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
std::unordered_map<void*, bool> g_barycentrics;
std::mutex g_psBaryMu;
std::unordered_map<uint64_t, std::shared_ptr<const std::vector<uint8_t>>> g_psBarySanitizedCache;
std::unordered_set<uint64_t> g_psBaryWarned;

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
    int emuArgsGfx = -1;
    int emuArgsCompute = -1;
    int emuOffGfx = -1;
    int emuOffCompute = -1;
    bool offIsCbv = false;
    std::vector<int32_t> gfxParamMap;
    std::vector<int32_t> computeParamMap;
    std::vector<std::pair<uint32_t, uint32_t>> gfxCbvShrink;
    bool mesh = false;           // root sig con visibilidad MESH/AMP reescrita
    bool variantsBuilt = false;  // gfxVariantRs + computeRs + params listos
    bool variantsDisabled = false;  // aux ausente: no reconstruir perezosamente
    std::vector<uint8_t> originalBlob;  // para construir variantes perezosas (sample ALL)
    uint32_t origFlags = 0;             // flags originales (paridad Rust v0.10.6)
    uint32_t gfxFlags = 0;              // flags variante GFX/host (all DENY_* limpiados + ALLOW_IA)
    std::vector<RsParamLayout> params;
    ComPtr<ID3D12RootSignature> gfxVariantRs;  // variante gfx (propia o game rs reescrita)
    ComPtr<ID3D12RootSignature> computeRs;     // variante compute (propia)
    ComPtr<ID3D12RootSignature> gameRsRetained;  // ref extra del RS original del juego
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
constexpr UINT kEmuOffDwords = 6;
constexpr UINT kRootSigBudget = 64;
constexpr UINT kOverheadFull = 3u * 2u + kEmuOffDwords;  // 12
constexpr UINT kOverheadCompact = 3u * 2u + 2u;          // 8
constexpr UINT kTier0MaxGroups = 65535;

inline uint32_t SatAddU32(uint32_t a, uint32_t b) noexcept {
    return (a > 0xFFFFFFFFu - b) ? 0xFFFFFFFFu : (a + b);
}

UINT RootCost(const D3D12_ROOT_PARAMETER1& p) {
    switch (p.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: return 1;
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: return p.Constants.Num32BitValues;
    default: return 2;
    }
}

D3D12_SHADER_VISIBILITY RemapVis(D3D12_SHADER_VISIBILITY v) {
    if (v == D3D12_SHADER_VISIBILITY_MESH) return D3D12_SHADER_VISIBILITY_VERTEX;
    if (v == D3D12_SHADER_VISIBILITY_AMPLIFICATION) return D3D12_SHADER_VISIBILITY_HULL;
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
    // Hito 6 (Objetivo 2): flags crudos y politica NaN para diagnostico.
    uint32_t flags = 0;
    bool nanFree = false;
};

// Hito 6: datos minimos para crear la variante FALLBACK (CS+GFX) de forma
// perezosa solo cuando un dispatch/indirect realmente la necesita. Se guardan
// copias de los bytecodes/stream y referencias AddRef de dev/RS; el dtor libera
// solo punteros no nulos.
struct DeferredFallback {
    ID3D12Device2* dev = nullptr;
    ID3D12RootSignature* computeRs = nullptr;
    ID3D12RootSignature* gameRs = nullptr;
    std::vector<char> baseStream;
    std::vector<uint8_t> psBytes;
    std::vector<uint8_t> csBytes;
    std::vector<uint8_t> vsBytes;
    std::vector<uint8_t> msBytes;  // bytecode MS original para DumpFailed
    std::string msHashHex;
    std::string psHashHex;
    std::string asHashHex;
    std::string layoutHashHex;
    std::string rootSigHashHex;
    uint32_t entryFlags = 0;
    uint64_t meshGroupId = 0;
    bool hasMgid = false;
    uint64_t layoutHash = 0;
    uint32_t bundleCrc = 0;
    uint32_t maxVerts = 0;
    uint32_t maxPrims = 0;
    uint32_t maxGroups = 0;
    uint32_t idxRegion = 0;
    uint32_t vertexBytes = 0;
    uint32_t variantFlags = 0;
    bool packedAttr = false;
    // Hito 6.1: persistencia de GfxFallback en pso_cache.bin v2.
    uint64_t gfxAuxHash = 0;
    bool podGfxStreamSafe = false;
    // Hito 8A: en hit Zero-Parse los bytecodes fallback se cargan bajo demanda
    // desde disco (<cacheRoot>/v11/<layout16>/fallback_{cs,vs}.dxil).
    bool lazyLoadFromDisk = false;
    bool isLine = false;
    // Hotfix v0.10.5 (paridad Rust v0.10.6 Bloque 3): flags para diagnostico
    // driver_pso_failure_detail de la variante GFX diferida.
    uint32_t origRsFlags = 0;
    uint32_t gfxRsFlags = 0;
    std::wstring cacheRoot;
    std::mutex mu;
    bool attempted = false;

    DeferredFallback() = default;
    DeferredFallback(const DeferredFallback&) = delete;
    DeferredFallback& operator=(const DeferredFallback&) = delete;
    ~DeferredFallback() {
        if (computeRs) computeRs->Release();
        if (gameRs) gameRs->Release();
        if (dev) dev->Release();
    }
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
    // Hito 7 Fase 3: soporte AS+MS y topologia LINE.
    bool hasAs = false;
    bool isLine = false;
    uint32_t asPayloadBytes = 0;
    ComPtr<ID3D12PipelineState> asCsPso;
    // Hito 8B (Tier-0): Direct Pull-VS (sin compute/scratch/barreras).
    struct Tier0Info {
        bool available = false;
        uint32_t maxPrims = 0;
        ComPtr<ID3D12PipelineState> gfx;
    } tier0;
    // Hito 6 (Objetivo 2): FAST promocionado sin entrada de registro tras
    // inspeccion estatica DXIL/PSO (bundle sanitizado, nunca NanFreeFast).
    bool autoFast = false;
    uint16_t entryIndexSize = 0;  // M8 (0 si sin entrada)
    uint16_t entryUviSize = 0;
    VariantInfo fast;
    VariantInfo fallback;
    std::shared_ptr<DeferredFallback> deferredFallback;  // FALLBACK perezoso (Hito 6)
    std::shared_ptr<RsEmuInfo> rsInfo;  // mantiene vivas las RS variantes
    ID3D12RootSignature* gameRs = nullptr;  // RS original del juego (game-owned)
    ID3D12RootSignature* gfxRs = nullptr;   // variante gfx usada por la emulacion
    ID3D12RootSignature* computeRs = nullptr;
    int emuUav = -1;
    int emuSrv = -1;
    int emuArgsGfx = -1;
    int emuArgsCompute = -1;
    int emuOffGfx = -1;
    int emuOffCompute = -1;
    bool offIsCbv = false;
    std::shared_ptr<const std::vector<int32_t>> gfxParamMap;
    std::shared_ptr<const std::vector<int32_t>> computeParamMap;
    std::shared_ptr<const std::vector<std::pair<uint32_t, uint32_t>>> gfxCbvShrink;
    std::string buildNote;
    // v0.10.14: dependencias topo resueltas perezosamente (el analisis DXIL se
    // cachea globalmente por ms_hash64; no se copia MS bytecode por PSO).
    std::optional<TopoDeps> topoDeps;
    bool topoAnalysisSuppressed = false;
    mutable std::mutex topoMu;  // protege topoDeps entre CLs
    // Hito 10 (v0.10.2, paridad Rust extra_stand_pso): PSO real retenido por el
    // proxy cuando el handle visible del juego es un dummy compute PSO o el
    // fallback null_vs construido desde el stream original.
    ComPtr<ID3D12PipelineState> extraStandPso;
};

// C4/R1: ownership retenida en estado heap process-lifetime (sin destructor
// estatico). g_psoOwnership conserva los PSOs emulados (y RS variantes) para
// que una command list ya grabada nunca use un PSO liberado; al salir el
// proceso no se llama Release desde estaticos (evita crash de driver teardown).
// Hito 5A: generacion del mapa EmuPso; se incrementa en RegisterPsoPointer
// para invalidar caches por ClState que referencian un EmuPso.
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

bool RegisterPsoPointer(void* key, const std::shared_ptr<EmuPso>& pso) {
    if (!key || !pso) return false;
    PsoState& st = PsoS();
    std::unique_lock<std::shared_mutex> lk(st.mu);
    auto it = st.map.find(key);
    if (it != st.map.end()) return it->second.get() == pso.get();
    if (st.map.size() >= 65536) st.map.erase(st.map.begin());
    st.map[key] = pso;
    g_emuPsoGen.fetch_add(1, std::memory_order_release);
    return true;
}

// Hito 10 (v0.10.2): colision de puntero contra el mapa PSO->EmuPso. Solo hay
// colision si el puntero pertenece a OTRO EmuPso (paridad Rust).
bool IsPsoPointerCollision(void* pso, const EmuPso* emu) noexcept {
    if (!pso) return true;
    try {
        std::shared_ptr<EmuPso> found = FindEmuPso(pso);
        if (!found) return false;
        return found.get() != emu;
    } catch (...) {
        return true;
    }
}

void UnregisterEmuPso(void* key) noexcept {
    if (!key) return;
    try {
        PsoState& st = PsoS();
        std::shared_ptr<EmuPso> removed;
        {
            std::unique_lock<std::shared_mutex> lk(st.mu);
            auto it = st.map.find(key);
            if (it != st.map.end()) {
                removed = it->second;
                st.map.erase(it);
                g_emuPsoGen.fetch_add(1, std::memory_order_release);
            }
        }
        if (removed) {
            const uint64_t k = removed->meshGroupId != 0 ? removed->meshGroupId : removed->layoutHash;
            NotifyPsoReleased(k);
        }
    } catch (...) {
    }
}

// Hotfix v0.10.9 (Bloque 3, paridad Rust ClState.emu_pso_cell/emu_pso_gen):
// cache EmuPso por CL con generacion global; evita buscarlo en el mapa de PSOs
// (y su lock) en cada draw.
EmuPso* GetCachedEmuPsoForCl(track::ClState& s) noexcept {
    const uint64_t gen = g_emuPsoGen.load(std::memory_order_acquire);
    if (s.emuPsoHold && s.emuPsoKey == s.pso && s.emuPsoGen == gen) {
        return static_cast<EmuPso*>(s.emuPsoHold.get());
    }
    try {
        std::shared_ptr<EmuPso> found = FindEmuPso(s.pso);
        if (!found) return nullptr;
        s.emuPsoKey = s.pso;
        s.emuPsoGen = gen;
        s.emuPsoHold = found;
        return found.get();
    } catch (...) {
        return nullptr;
    }
}

bool IsSupportedPsoRiid(REFIID riid) noexcept {
    return riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) ||
           riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12Pageable) ||
           riid == __uuidof(ID3D12PipelineState);
}

// ---------------------------------------------------------------------------
// Device resources perezosos (scratch 256 MiB + draw args 64 KiB + trash + upload ring)
// Hito 5B (ABI 11): layout de scratch ampliado; mismas constantes que
// mh::dxil::kScratchCap/kDrawArgsOffset/kTrashOffset (contrato del conversor).
// ---------------------------------------------------------------------------
constexpr uint32_t kScratchCap = 48u << 20;
constexpr uint32_t kDrawArgsRegionBytes = 64u * 1024u;
constexpr uint32_t kIndirectDrawArgStride = 20u;
constexpr uint32_t kIndirectCountReserveBytes = 256u;
constexpr uint32_t kMaxFastGroups =
    (kDrawArgsRegionBytes - kIndirectCountReserveBytes) / kIndirectDrawArgStride;  // 3264
constexpr uint32_t kDrawArgsOffset = kScratchCap;
constexpr uint32_t kEmuVsParamsOffset = kDrawArgsOffset + kMaxFastGroups * kIndirectDrawArgStride;
constexpr uint32_t kEmuVsParamsBytes = 32u;
constexpr uint32_t kIndirectCountOffset = kDrawArgsOffset + kDrawArgsRegionBytes - 16u;
constexpr uint32_t kTrashOffset = kScratchCap + kDrawArgsRegionBytes;
constexpr UINT64 kScratchTrash = 1ull << 20;
constexpr UINT64 kScratchTotal = mh::dxil::kScratchTotal;
constexpr uint64_t kScratchFallbackVtxCap = 4ull << 20;
constexpr uint64_t kFenceWaitBudgetMs = 2000ull;
constexpr uint64_t kFenceWaitPollUs = 100ull;
constexpr uint64_t kPacingWaitBudgetMs = 5000ull;
constexpr uint32_t kPacingWaitSliceMs = 500u;
constexpr uint64_t kMaxTopoBatchChunks = 4096ull;
// Hito 6 (Objetivo 1): ExecuteIndirect(DISPATCH_MESH) con hasta 4096 comandos
// por llamada (limite practico > 64; el loop CPU y el pre-pass GPU se trocean
// de forma segura), stride maximo soportado 512 B y buffer de registros
// normalizados de 4096 * 512 B = 2 MiB.
constexpr uint32_t kMaxIndirectCommands = 4096;
constexpr uint32_t kMaxIndirectRecordStride = 512;
constexpr uint64_t kIndirectNormBytes = static_cast<uint64_t>(kMaxIndirectCommands) * kMaxIndirectRecordStride;
constexpr uint64_t kIndirectDrawRecBytes = 1024;
constexpr uint32_t kIndirectCountThreads = 64;
constexpr uint32_t kIndirectCountMaxGroups = 65535;

// Estado de lectura combinado del buffer normalizado: ExecuteIndirect lo lee
// como argument/count buffer (INDIRECT_ARGUMENT) y CopyBufferRegion copia los
// prefijos al record combinado (COPY_SOURCE).
constexpr D3D12_RESOURCE_STATES kNormReadState =
    D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE |
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// Buffer de argumentos leido por el CS/AS (SRV) y consumido por ExecuteIndirect
// (+ COPY_SOURCE cuando hay prefijos). Nullopt si no aplica.
inline std::optional<D3D12_RESOURCE_STATES> IndirectArgsReadState(bool countIsNull, bool hasPrefix,
                                                                 D3D12_HEAP_TYPE argsHeap) noexcept {
    if (!countIsNull || argsHeap == D3D12_HEAP_TYPE_UPLOAD) return std::nullopt;
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (hasPrefix) st |= D3D12_RESOURCE_STATE_COPY_SOURCE;
    return st;
}

struct InternalSigKey {
    const void* rootSig = nullptr;
    const void* gameSig = nullptr;
    uint32_t commandType = 0;
    uint32_t commandBytes = 0;
    uint64_t layoutFingerprint = 0;
    bool operator==(const InternalSigKey& o) const noexcept {
        return rootSig == o.rootSig && gameSig == o.gameSig && commandType == o.commandType &&
               commandBytes == o.commandBytes && layoutFingerprint == o.layoutFingerprint;
    }
};

struct InternalSigKeyHash {
    size_t operator()(const InternalSigKey& k) const noexcept {
        uint64_t h = reinterpret_cast<uintptr_t>(k.rootSig);
        h = registry::Mix64(h ^ (reinterpret_cast<uintptr_t>(k.gameSig) * 0x9E3779B97F4A7C15ull));
        const uint64_t tail = (static_cast<uint64_t>(k.commandType) << 32) |
                              static_cast<uint64_t>(k.commandBytes);
        h = registry::Mix64(h ^ tail);
        return static_cast<size_t>(registry::Mix64(h ^ k.layoutFingerprint));
    }
};

#ifdef MESH_HYBRID_WITH_DXIL
static_assert(kScratchCap == mh::dxil::kScratchCap, "kScratchCap debe coincidir con dxil");
static_assert(kDrawArgsOffset == mh::dxil::kDrawArgsOffset, "kDrawArgsOffset debe coincidir con dxil");
static_assert(kTrashOffset == mh::dxil::kTrashOffset, "kTrashOffset debe coincidir con dxil");
static_assert(kEmuVsParamsOffset == mh::dxil::kEmuVsParamsOffset, "kEmuVsParamsOffset debe coincidir con dxil");
static_assert(kIndirectCountOffset == mh::dxil::kIndirectCountOffset, "kIndirectCountOffset debe coincidir con dxil");
static_assert(kScratchCap == (48u << 20), "kScratchCap 48 MiB");
static_assert(kMaxFastGroups == mh::dxil::kMaxFastGroups, "kMaxFastGroups debe coincidir con dxil");
static_assert(kScratchTotal == mh::dxil::kScratchTotal, "kScratchTotal debe coincidir con dxil");
static_assert(kScratchCapBytes == mh::dxil::kScratchCap, "kScratchCapBytes debe coincidir con dxil");
static_assert(kScratchDrawArgsOffset == mh::dxil::kDrawArgsOffset,
              "kScratchDrawArgsOffset debe coincidir con dxil");
static_assert(kScratchDrawArgsRegionBytes == mh::dxil::kDrawArgsRegionBytes,
              "kScratchDrawArgsRegionBytes debe coincidir con dxil");
static_assert(kScratchItemMaxRel == static_cast<uint64_t>(mh::dxil::kTrashOffset) + mh::dxil::kTrashRegionBytes,
              "kScratchItemMaxRel debe ser K_TRASH_OFFSET + K_TRASH_REGION_BYTES");
static_assert(kScratchItemMaxRel <= kScratchTotal, "kScratchItemMaxRel debe caber en kScratchTotal");
#endif

// ---------------------------------------------------------------------------
// Hito 9 (Hito 6 Rust): profiler GPU opt-in (MESH_HYBRID_PROFILE_GPU=1).
// Flag cacheado en static bool; con el flag apagado no se ejecuta ningun
// trabajo extra (ni consultas de dispositivo ni callbacks COM).
// ---------------------------------------------------------------------------
bool AsciiEqualsIgnoreCase(const char* a, const char* b) noexcept {
    while (*a && *b) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

bool ProfileGpuEnabled() noexcept {
    static const bool enabled = []() noexcept {
        char v[64]{};
        const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_PROFILE_GPU", v, 63);
        if (n == 0 || n >= 63) return false;
        v[n] = '\0';
        if (std::strcmp(v, "1") == 0) return true;
        return AsciiEqualsIgnoreCase(v, "true") || AsciiEqualsIgnoreCase(v, "on");
    }();
    return enabled;
}

constexpr uint32_t kProfSlots = 256;
constexpr uint32_t kProfTimestampsPerSample = 4;

void ProfLog(const char* level, const std::string& msg) {
    if (!msg.empty()) std::fprintf(stderr, "%s\n", msg.c_str());
    mh::DiagLog(level, msg);
}

std::string HexHr(HRESULT hr) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
    return std::string(b);
}

// Hito 9/v0.10.2: cada slot del upload ring ocupa 256 B:
//  - +0   : datos de off `[ox, oy, oz, nx, ny, nz]` (CBV en modo compact)
//  - +128 : dims `[nx, ny, nz, 0, udiv_magic(nx), udiv_magic(ny), 0, 0]`
constexpr uint32_t kUploadSlotBytes = 256;
constexpr uint32_t kUploadDimsOffset = 128;
constexpr uint32_t kUploadDimsU32Offset = kUploadDimsOffset / 4;
constexpr uint32_t kUploadSlotU32s = kUploadSlotBytes / 4;

// Hotfix v0.10.8 (Bloque 2): bloque de upload ring (4096 slots x 256 B = 1 MiB)
// persistente con mapeo CPU. Se crean bajo demanda hasta kUploadMaxBlocks (32).
struct UploadBlock {
    ComPtr<ID3D12Resource> resource;
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    UINT* ptr = nullptr;
};

inline void WriteUploadDimsSlot(UINT* base, const UINT off[6], uint32_t nx, uint32_t ny, uint32_t nz) noexcept {
    if (!base) return;
    for (size_t j = 0; j < 6; ++j) base[j] = off[j];
    UINT* dims = base + kUploadDimsU32Offset;
    dims[0] = nx;
    dims[1] = ny;
    dims[2] = nz;
    dims[3] = 0u;
    dims[4] = PackFastUdivMagic(nx);
    dims[5] = PackFastUdivMagic(ny);
    dims[6] = 0u;
    dims[7] = 0u;
}

struct GpuProfiler {
    struct Pending {
        uint32_t slot = 0;
        uint64_t fv = 0;
        uint32_t nx = 0;
        uint32_t ny = 0;
        uint32_t nz = 0;
        bool fused = false;
    };

    bool tried = false;
    bool ok = false;
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> readback;
    const uint64_t* readbackPtr = nullptr;
    uint32_t nextSlot = 0;
    std::vector<Pending> pending;
    uint64_t freq = 0;
    uint64_t samplesDone = 0;
    double sumCsUs = 0.0;
    double sumBarrierUs = 0.0;
    double sumVsPsUs = 0.0;
    double sumTotalUs = 0.0;
    uint32_t lastNx = 0;
    uint32_t lastNy = 0;
    uint32_t lastNz = 0;
    bool lastFused = false;

    bool ensureInit(ID3D12Device* dev, decltype(EmuClOps::createBuffer) createBuf) {
        if (tried) return ok;
        tried = true;
        if (!dev || !createBuf) return false;
        D3D12_QUERY_HEAP_DESC desc{};
        desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        desc.Count = kProfSlots * kProfTimestampsPerSample;
        desc.NodeMask = 0;
        ID3D12QueryHeap* rawHeap = nullptr;
        const HRESULT hr = dev->CreateQueryHeap(&desc, IID_PPV_ARGS(&rawHeap));
        if (FAILED(hr) || !rawHeap) {
            ProfLog("warn", "[gpu_prof] create_query_heap failed hr=" + HexHr(hr));
            return false;
        }
        heap.Attach(rawHeap);
        const uint64_t rbBytes =
            static_cast<uint64_t>(kProfSlots) * static_cast<uint64_t>(kProfTimestampsPerSample) * 8ull;
        ID3D12Resource* rawRb = nullptr;
        const HRESULT hrRb = createBuf(dev, D3D12_HEAP_TYPE_READBACK, rbBytes, D3D12_RESOURCE_FLAG_NONE,
                                       D3D12_RESOURCE_STATE_COPY_DEST, &rawRb);
        if (FAILED(hrRb) || !rawRb) {
            ProfLog("warn", "[gpu_prof] create readback failed hr=" + HexHr(hrRb));
            return false;
        }
        readback.Attach(rawRb);
        void* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(rbBytes)};
        const HRESULT hrMap = readback->Map(0, &range, &mapped);
        if (FAILED(hrMap) || !mapped) {
            ProfLog("warn", "[gpu_prof] map readback failed hr=" + HexHr(hrMap));
            return false;
        }
        readbackPtr = static_cast<const uint64_t*>(mapped);
        ok = true;
        return true;
    }

    bool allocSlot(uint32_t& outSlot) noexcept {
        if (!ok) return false;
        outSlot = nextSlot;
        nextSlot = (nextSlot + 1u) % kProfSlots;
        return true;
    }

    void harvest(uint64_t completed, uint64_t freqIn) {
        if (freqIn != 0) freq = freqIn;
        const uint64_t effFreq = (freqIn != 0) ? freqIn : freq;
        if (!ok || effFreq == 0 || !readbackPtr || pending.empty()) return;
        const double usPerTick = 1000000.0 / static_cast<double>(effFreq);
        size_t i = 0;
        while (i < pending.size()) {
            const Pending p = pending[i];
            if (p.fv > completed) {
                ++i;
                continue;
            }
            pending[i] = pending.back();
            pending.pop_back();
            const size_t base = static_cast<size_t>(p.slot) * kProfTimestampsPerSample;
            const uint64_t t0 = readbackPtr[base + 0];
            const uint64_t t1 = readbackPtr[base + 1];
            const uint64_t t2 = readbackPtr[base + 2];
            const uint64_t t3 = readbackPtr[base + 3];
            char buf[512];
            if (samplesDone == 0) {
                std::snprintf(buf, sizeof buf,
                              "[gpu_prof_raw] slot=%u fv=%llu completed=%llu freq=%llu dims=%ux%ux%u fused=%s "
                              "t=[%llu,%llu,%llu,%llu]",
                              static_cast<unsigned>(p.slot), static_cast<unsigned long long>(p.fv),
                              static_cast<unsigned long long>(completed),
                              static_cast<unsigned long long>(effFreq), static_cast<unsigned>(p.nx),
                              static_cast<unsigned>(p.ny), static_cast<unsigned>(p.nz),
                              p.fused ? "true" : "false", static_cast<unsigned long long>(t0),
                              static_cast<unsigned long long>(t1), static_cast<unsigned long long>(t2),
                              static_cast<unsigned long long>(t3));
                ProfLog("info", buf);
            }
            if (t3 >= t0 && t1 >= t0 && t2 >= t1 && t3 >= t2 && t0 != 0) {
                const double csUs = static_cast<double>(t1 - t0) * usPerTick;
                const double barUs = static_cast<double>(t2 - t1) * usPerTick;
                const double vsUs = static_cast<double>(t3 - t2) * usPerTick;
                const double totUs = static_cast<double>(t3 - t0) * usPerTick;
                if (lastNx != p.nx || lastNy != p.ny || lastNz != p.nz || lastFused != p.fused) {
                    samplesDone = 0;
                    sumCsUs = 0.0;
                    sumBarrierUs = 0.0;
                    sumVsPsUs = 0.0;
                    sumTotalUs = 0.0;
                    lastNx = p.nx;
                    lastNy = p.ny;
                    lastNz = p.nz;
                    lastFused = p.fused;
                }
                ++samplesDone;
                sumCsUs += csUs;
                sumBarrierUs += barUs;
                sumVsPsUs += vsUs;
                sumTotalUs += totUs;
                if (samplesDone == 1 || (samplesDone % 32u) == 0u || pending.empty()) {
                    const double n = static_cast<double>(samplesDone);
                    std::snprintf(buf, sizeof buf,
                                  "[gpu_prof] dims=%ux%ux%u fused=%s n=%llu avg_cs_us=%.3f avg_bar_us=%.3f "
                                  "avg_vs_ps_us=%.3f avg_total_us=%.3f",
                                  static_cast<unsigned>(p.nx), static_cast<unsigned>(p.ny),
                                  static_cast<unsigned>(p.nz), p.fused ? "true" : "false",
                                  static_cast<unsigned long long>(samplesDone), sumCsUs / n, sumBarrierUs / n,
                                  sumVsPsUs / n, sumTotalUs / n);
                    ProfLog("info", buf);
                }
            }
        }
    }
};

struct SmallRangeList {
    static constexpr size_t kInline = 4;
    std::pair<uint64_t, uint64_t> inline_[kInline]{};
    size_t inlineLen = 0;
    std::vector<std::pair<uint64_t, uint64_t>> spill;

    bool Contains(const std::pair<uint64_t, uint64_t>& r) const noexcept {
        for (size_t i = 0; i < inlineLen; ++i) {
            if (inline_[i] == r) return true;
        }
        for (const auto& s : spill) {
            if (s == r) return true;
        }
        return false;
    }
    void PushUnique(uint64_t lo, uint64_t hi) {
        if (lo >= hi) return;
        const std::pair<uint64_t, uint64_t> r{lo, hi};
        if (Contains(r)) return;
        if (inlineLen < kInline) {
            inline_[inlineLen++] = r;
        } else {
            spill.push_back(r);
        }
    }
    void ExtendExact(uint64_t lo, uint64_t oldHi, uint64_t newHi) {
        if (newHi <= oldHi) return;
        for (size_t i = 0; i < inlineLen; ++i) {
            if (inline_[i].first == lo && inline_[i].second == oldHi) {
                inline_[i].second = newHi;
                return;
            }
        }
        for (auto& s : spill) {
            if (s.first == lo && s.second == oldHi) {
                s.second = newHi;
                return;
            }
        }
        PushUnique(lo, newHi);
    }
    bool IsEmpty() const noexcept { return inlineLen == 0 && spill.empty(); }
    template <typename Fn>
    void ForEach(Fn&& fn) const {
        for (size_t i = 0; i < inlineLen; ++i) fn(inline_[i].first, inline_[i].second);
        for (const auto& s : spill) fn(s.first, s.second);
    }
    SmallRangeList() = default;
    SmallRangeList(const SmallRangeList&) = default;
    SmallRangeList& operator=(const SmallRangeList&) = default;
    SmallRangeList(SmallRangeList&&) = default;
    SmallRangeList& operator=(SmallRangeList&&) = default;
};

// Mutex adaptativo para recordMu: las secciones criticas de grabacion son
// cortas (microsegundos) y varias command lists del mismo dispositivo las
// comparten. Giramos un numero acotado de veces con try_lock para evitar el
// coste de suspender/reanudar hilos; si persiste la contencion, se delega en
// std::mutex (bloqueo del sistema).
class AdaptiveMutex {
public:
    void lock() noexcept {
        for (unsigned spins = 0; spins < 512u; ++spins) {
            if (mu_.try_lock()) return;
            YieldProcessor();
        }
        mu_.lock();
    }
    bool try_lock() noexcept {
        for (unsigned spins = 0; spins < 512u; ++spins) {
            if (mu_.try_lock()) return true;
            YieldProcessor();
        }
        return mu_.try_lock();
    }
    void unlock() noexcept { mu_.unlock(); }

private:
    std::mutex mu_;
};

struct ScratchOwner {
    uint64_t ownerCl = 0;
    // Generacion de grabacion del ClState propietario (emuScratchGen).
    uint64_t gen = 0;
    // ScratchOwnerKind (0=Fast, 1=Fallback, 2=As).
    uint8_t kind = 0;
    uint64_t base = 0;
    uint64_t fence = 0;
    uint32_t slotStart = 0;
    uint32_t slotLen = 0;
    SmallRangeList ranges;
    SmallRangeList trash;
};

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
    uint32_t scratchRingSlots = kScratchFusionBatchCap;
    uint64_t scratchSlotStride = kScratchFallbackVtxCap;
    uint64_t scratchTotalBytes = kScratchTotal;
    // Hotfix v0.10.9+: owners scratch por CL + bitmap/compact slot runs.
    std::vector<ScratchOwner> scratchOwners;
    uint32_t scratchSubmittedOwners = 0;
    uint64_t scratchFastUsed[kScratchFastBitmapWords] = {};
    uint32_t scratchFastScanHint = 0;
    uint32_t scratchAsOwnerCount = 0;
    uint32_t scratchLegacyFallbackOwnerCount = 0;
    uint64_t scratchBaseMax = 0;
    uint64_t scratchFallbackStart = 0;
    uint32_t scratchFastSlotCount = 0;
    // Hotfix v0.10.8 (Bloque 2): upload ring multi-bloque (4096 slots x 256 B
    // por bloque, hasta 32 bloques = 32 MiB / 131072 slots). Los slots se
    // reciclan solo cuando el fence de GPU del slot completo.
    std::vector<UploadBlock> uploadBlocks;
    ComPtr<ID3D12Fence> fence;
    // Hito 10 (v0.10.1): fence propia del TopologyCache (readback del compactor).
    // Best-effort: si falla su creacion el compactor falla cerrado.
    ComPtr<ID3D12Fence> topoFence;
    // Override solo test: simula fallo de CreateFence(topo) para cubrir el
    // fail-safe que deshabilita TopologyCache sin fence dedicada.
    bool topoFenceMissingOverride = false;
    // Contador monotonico u64 de topoFence; se incrementa SOLO bajo submitMu.
    uint64_t topoFenceNext = 0;
    // Hotfix v0.10.5 (paridad Rust v0.10.6): ultimo fence value senalado en
    // `fence` por ExecuteCommandLists (protegido por recordMu). Se usa para
    // estampar los recursos retirados de TopologyCache (retencion diferida).
    uint64_t submittedFence = 0;
    // Hito 5B: firmas internas {DISPATCH} stride 12 y {DRAW_INDEXED} stride 20.
    ComPtr<ID3D12CommandSignature> dispatchSig;
    ComPtr<ID3D12CommandSignature> drawIndexedSig;
    // M1 (auditoria): 256 B en upload heap con ceros para resetear GPU-side el
    // contador kIndirectCountOffset y servir de CBV cero en modo compact.
    ComPtr<ID3D12Resource> zeroBlob;
    D3D12_GPU_VIRTUAL_ADDRESS zeroVA = 0;
    D3D12_GPU_VIRTUAL_ADDRESS indirectMarkerVA = 0;
    HANDLE pacingEvent = nullptr;
    // Hito 7 Fase 3: buffer de 256 B en default heap para copiar dispatchArgs
    // {x,y,z} desde scratch (UAV -> COPY_SOURCE) hacia INDIRECT_ARGUMENT sin
    // conflicto de estados simultaneos en el mismo recurso.
    ComPtr<ID3D12Resource> asDispatchArgBuf;
    D3D12_RESOURCE_STATES asDispatchArgState = D3D12_RESOURCE_STATE_COMMON;

    // Hito 6: pre-pass GPU de pCountBuffer (shader compute interno compilado
    // por DXC COM + root signature/PSO propios) y buffer normalizado de
    // registros (normBuf). Los registros >= count se ponen a cero para no-op.
    ComPtr<ID3D12RootSignature> countPrepRs;
    ComPtr<ID3D12PipelineState> countPrepPso;
    bool countPrepTried = false;
    bool countPrepOk = false;
    ComPtr<ID3D12Resource> normBuf;
    D3D12_GPU_VIRTUAL_ADDRESS normVA = 0;
    bool normBufOk = false;
    D3D12_RESOURCE_STATES normState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES committedNormState = D3D12_RESOURCE_STATE_COMMON;
    // Hito 6: record combinado [prefijos][DRAW_INDEXED] para firmas con
    // argumentos previos (copia GPU de prefijos + args escritos por el CS).
    ComPtr<ID3D12Resource> drawRecBuf;
    D3D12_GPU_VIRTUAL_ADDRESS drawRecVA = 0;
    bool drawRecBufOk = false;
    D3D12_RESOURCE_STATES drawRecState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES committedDrawRecState = D3D12_RESOURCE_STATE_COMMON;
    // Firmas internas cacheadas por (root signature, firma juego, comando).
    std::unordered_map<InternalSigKey, ComPtr<ID3D12CommandSignature>, InternalSigKeyHash> internalSigs;

    // C3/R5: serializacion de la grabacion de DispatchMesh emulado.
    // Hotfix v0.10.9 (Bloque 2): el estado fisico del scratch es POR CL
    // (ClState.emuScratchState) y cada CL graba su cadena completa
    // kEmuScratchRead -> UAV -> kEmuScratchRead; no existe estado global.
    AdaptiveMutex recordMu;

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

    // Hito 9 (Hito 6 Rust): profiler GPU opt-in (protegido por recordMu).
    GpuProfiler profiler;
    // Hito 9 (Hito 6 Rust): Tier-0 Indexed (TopologyCache VRAM) + compactor
    // GPU perezoso. Protegidos por recordMu (mismo lock de grabacion).
    TopoCacheStore<TopoGpuEntry> topoCache{TopoCacheBudgetBytes()};
    TopoCompactor topoCompactor;
    std::vector<uint64_t> topoTrackedVasScratch;
    uint64_t topoPlanCalls = 0;
    uint64_t topoCanAdmitCalls = 0;
    std::atomic<uint64_t> topoFenceQueries{0};

    ~EmuDevice() {
        if (pacingEvent) {
            CloseHandle(pacingEvent);
            pacingEvent = nullptr;
        }
        for (UploadBlock& b : uploadBlocks) {
            if (b.resource && b.ptr) b.resource->Unmap(0, nullptr);
            b.ptr = nullptr;
        }
        uploadBlocks.clear();
        // Teardown del dispositivo: soltar recursos retenidos por TopologyCache.
        try {
            topoCache.ClearPendingRelease();
        } catch (...) {
        }
    }
};

// ---------------------------------------------------------------------------
// Hotfix v0.10.9 (Bloque 2, paridad Rust engine.rs): scratch por CL con
// owners por generacion, reciclado por fence y rutas de aislamiento.
// ---------------------------------------------------------------------------
void Diag(const char* level, const std::string& msg);

inline uint64_t SatMulU64(uint64_t a, uint64_t b) noexcept {
    if (a == 0ull || b == 0ull) return 0ull;
    if (a > (std::numeric_limits<uint64_t>::max)() / b) return (std::numeric_limits<uint64_t>::max)();
    return a * b;
}

uint64_t CompletedDeviceFence(const EmuDevice& d) noexcept {
    return (d.fence && d.fence.Get()) ? d.fence->GetCompletedValue() : 0ull;
}

std::atomic<uint64_t> g_scratchClampedCount{0};
std::atomic<uint64_t> g_scratchAllocFailedCount{0};
std::atomic<uint64_t> g_indirectSkipCount{0};
std::atomic<uint64_t> g_maxObservedInflight{0};
std::atomic<uint64_t> g_inflightWaitCount{0};
std::atomic<uint64_t> g_pacingWarnCount{0};
thread_local ScratchAllocDiag g_scratchAllocDiagTls{};
thread_local bool g_scratchAllocDiagSet = false;

bool TakeScratchAllocDiagImpl(ScratchAllocDiag& out) noexcept {
    if (!g_scratchAllocDiagSet) return false;
    out = g_scratchAllocDiagTls;
    g_scratchAllocDiagSet = false;
    return true;
}

void RecordScratchAllocDiag(const EmuDevice& d, uint64_t neededBytes) noexcept {
    g_scratchAllocFailedCount.fetch_add(1, std::memory_order_relaxed);
    ScratchAllocDiag diag{};
    diag.neededBytes = neededBytes;
    ScratchFastBitmapFreeStats(d.scratchFastUsed, kScratchFastBitmapWords, d.scratchFastSlotCount,
                               diag.freeSlots, diag.maxRun);
    g_scratchAllocDiagTls = diag;
    g_scratchAllocDiagSet = true;
}

void NoteScratchClamped(const char* reason, uint64_t usedIdxBytes) noexcept {
    g_scratchClampedCount.fetch_add(1, std::memory_order_relaxed);
    if (mh::CaptureIsEnabled()) {
        Diag("warn", std::string("emu: scratch_clamped reason=") + (reason ? reason : "?") +
                         " used_idx_bytes=" + std::to_string(usedIdxBytes));
    }
}

bool WaitDeviceFenceAtLeast(const EmuDevice& d, uint64_t target,
                            std::chrono::steady_clock::time_point deadline) noexcept {
    if (!d.fence || !d.fence.Get()) return false;
    for (;;) {
        const uint64_t completed = CompletedDeviceFence(d);
        if (completed >= target) return true;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        const auto remainingUs =
            std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        uint64_t pollUs = kFenceWaitPollUs;
        if (remainingUs > 0 && static_cast<uint64_t>(remainingUs) < pollUs) {
            pollUs = static_cast<uint64_t>(remainingUs);
        }
        if (pollUs < 1ull) pollUs = 1ull;
        std::this_thread::sleep_for(std::chrono::microseconds(pollUs));
    }
}

void LogPacingWarn(const std::string& msg) noexcept {
    const uint64_t n = g_pacingWarnCount.fetch_add(1, std::memory_order_relaxed);
    if (mh::CaptureIsEnabled() && (n < 16ull || (n % 1024ull) == 0ull)) {
        Diag("warn", msg);
    }
}

HANDLE EnsurePacingEvent(EmuDevice& d) noexcept {
    if (d.pacingEvent) return d.pacingEvent;
    HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!h) {
        LogPacingWarn("emu: pacing CreateEventW fallo; se omite espera con evento");
        return nullptr;
    }
    d.pacingEvent = h;
    return h;
}

bool WaitPacingFence(ID3D12Fence* fence, HANDLE event, uint64_t target,
                     std::chrono::steady_clock::time_point deadline) noexcept {
    if (!fence) return false;
    bool useEvent = event != nullptr;
    for (;;) {
        const uint64_t completed = fence->GetCompletedValue();
        if (completed >= target) return true;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        const auto rem = deadline - now;
        if (useEvent) {
            ResetEvent(event);
            const HRESULT hr = fence->SetEventOnCompletion(target, event);
            if (FAILED(hr)) {
                char hrb[24];
                std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
                LogPacingWarn(std::string("emu: pacing SetEventOnCompletion fallo hr=") + hrb +
                              "; se usa polling acotado");
                useEvent = false;
            } else {
                const auto remMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(rem).count();
                uint64_t slice = remMs > 0 ? static_cast<uint64_t>(remMs) : 1ull;
                if (slice > kPacingWaitSliceMs) slice = kPacingWaitSliceMs;
                if (slice < 1ull) slice = 1ull;
                const DWORD wr = WaitForSingleObject(event, static_cast<DWORD>(slice));
                if (wr == WAIT_OBJECT_0 || wr == WAIT_TIMEOUT) continue;
                LogPacingWarn("emu: pacing WaitForSingleObject fallo result=" + std::to_string(wr) +
                              "; se usa polling acotado");
                useEvent = false;
            }
        }
        const uint64_t remUs = static_cast<uint64_t>(
            (std::max)(static_cast<int64_t>(0),
                       std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count()));
        uint64_t poll = kFenceWaitPollUs < remUs ? kFenceWaitPollUs : remUs;
        if (poll < 1ull) poll = 1ull;
        std::this_thread::sleep_for(std::chrono::microseconds(poll));
    }
}

bool AllocConflictsOwner(const ScratchSlotAlloc& alloc, const ScratchOwner& o) noexcept {
    const std::pair<uint64_t, uint64_t> live[3] = {
        {alloc.idxLo, alloc.idxHi}, {alloc.vtxLo, alloc.vtxHi}, {alloc.extraLo, alloc.extraHi}};
    bool conflict = false;
    for (int i = 0; i < 3 && !conflict; ++i) {
        const uint64_t alo = live[i].first;
        const uint64_t ahi = live[i].second;
        if (alo >= ahi) continue;
        o.ranges.ForEach([&](uint64_t olo, uint64_t ohi) {
            if (alo < ohi && olo < ahi) conflict = true;
        });
        if (!conflict) {
            o.trash.ForEach([&](uint64_t tlo, uint64_t thi) {
                if (alo < thi && tlo < ahi) conflict = true;
            });
        }
    }
    if (!conflict && alloc.trashLo < alloc.trashHi) {
        o.ranges.ForEach([&](uint64_t olo, uint64_t ohi) {
            if (alloc.trashLo < ohi && olo < alloc.trashHi) conflict = true;
        });
    }
    return conflict;
}

template <typename Fn>
size_t RemoveScratchOwnersWhere(EmuDevice& d, Fn&& shouldRemove) {
    auto& owners = d.scratchOwners;
    size_t write = 0;
    size_t removed = 0;
    for (size_t read = 0; read < owners.size(); ++read) {
        if (shouldRemove(owners[read])) {
            const ScratchOwner& o = owners[read];
            if (o.slotLen > 0u) {
                ScratchFastBitmapClear(d.scratchFastUsed, kScratchFastBitmapWords, o.slotStart, o.slotLen);
            }
            if (o.kind == static_cast<uint8_t>(ScratchOwnerKind::kAs)) {
                if (d.scratchAsOwnerCount > 0u) --d.scratchAsOwnerCount;
            } else if (o.slotLen == 0u && o.kind == static_cast<uint8_t>(ScratchOwnerKind::kFallback)) {
                if (d.scratchLegacyFallbackOwnerCount > 0u) --d.scratchLegacyFallbackOwnerCount;
            }
            ++removed;
        } else {
            if (write != read) owners[write] = std::move(owners[read]);
            ++write;
        }
    }
    owners.resize(write);
    return removed;
}

void PushScratchOwner(EmuDevice& d, ScratchOwner&& owner) {
    if (owner.kind == static_cast<uint8_t>(ScratchOwnerKind::kAs)) {
        ++d.scratchAsOwnerCount;
    } else if (owner.slotLen == 0u && owner.kind == static_cast<uint8_t>(ScratchOwnerKind::kFallback)) {
        ++d.scratchLegacyFallbackOwnerCount;
    }
    d.scratchOwners.push_back(std::move(owner));
}

void DrainScratchOwners(EmuDevice& d) {
    if (d.scratchSubmittedOwners == 0u || d.scratchOwners.empty()) return;
    const uint64_t completed = CompletedDeviceFence(d);
    const size_t removed = RemoveScratchOwnersWhere(d, [completed](const ScratchOwner& o) noexcept {
        return ScratchOwnerShouldDrain(o.fence, completed);
    });
    if (removed != 0u) {
        uint32_t submitted = 0;
        for (const ScratchOwner& o : d.scratchOwners) {
            if (o.fence != 0ull) ++submitted;
        }
        d.scratchSubmittedOwners = submitted;
    }
}

bool MinInflightScratchFence(const EmuDevice& d, uint64_t completed, uint64_t& outFence) noexcept {
    bool found = false;
    uint64_t best = 0;
    for (const ScratchOwner& o : d.scratchOwners) {
        if (o.fence == 0ull || o.fence <= completed) continue;
        if (!found || o.fence < best) {
            best = o.fence;
            found = true;
        }
    }
    if (found) outFence = best;
    return found;
}

bool HasForeignFastConflictOwner(const EmuDevice& d, uint64_t ownerCl) noexcept {
    for (const ScratchOwner& o : d.scratchOwners) {
        if (o.ownerCl != ownerCl &&
            (o.kind == static_cast<uint8_t>(ScratchOwnerKind::kAs) || o.slotLen > 0u)) {
            return true;
        }
    }
    return false;
}

bool ScratchAllocConflictsForeignAs(const EmuDevice& d, uint64_t ownerCl,
                                    const ScratchSlotAlloc& alloc) noexcept {
    for (const ScratchOwner& o : d.scratchOwners) {
        if (o.kind != static_cast<uint8_t>(ScratchOwnerKind::kAs) || o.ownerCl == ownerCl) continue;
        if (AllocConflictsOwner(alloc, o)) return true;
    }
    return false;
}

bool ScratchAllocConflictsOwners(const EmuDevice& d, uint64_t skipOwnerCl,
                                 const ScratchSlotAlloc& alloc) noexcept {
    for (const ScratchOwner& o : d.scratchOwners) {
        if (skipOwnerCl != ~0ull && o.ownerCl == skipOwnerCl) continue;
        if (o.slotLen == 0u && o.kind == static_cast<uint8_t>(ScratchOwnerKind::kFallback)) continue;
        if (AllocConflictsOwner(alloc, o)) return true;
    }
    return false;
}

bool ScratchAllocConflictsLegacyOrForeign(const EmuDevice& d, uint64_t ownerCl,
                                          const ScratchSlotAlloc& alloc, size_t skipIdx) noexcept {
    for (size_t idx = 0; idx < d.scratchOwners.size(); ++idx) {
        if (idx == skipIdx) continue;
        const ScratchOwner& o = d.scratchOwners[idx];
        if (o.slotLen == 0u && o.kind == static_cast<uint8_t>(ScratchOwnerKind::kFallback)) continue;
        if (o.ownerCl == ownerCl &&
            (o.kind == static_cast<uint8_t>(ScratchOwnerKind::kAs) || o.slotLen > 0u)) {
            continue;
        }
        if (AllocConflictsOwner(alloc, o)) return true;
    }
    return false;
}

bool ScratchExtensionConflictsOwners(const EmuDevice& d, uint64_t ownerCl, size_t skipIdx,
                                     uint64_t oldEnd, uint64_t newEnd) noexcept {
    if (oldEnd >= newEnd) return false;
    for (size_t idx = 0; idx < d.scratchOwners.size(); ++idx) {
        if (idx == skipIdx) continue;
        const ScratchOwner& o = d.scratchOwners[idx];
        if (o.slotLen == 0u && o.kind == static_cast<uint8_t>(ScratchOwnerKind::kFallback)) continue;
        if (o.ownerCl == ownerCl &&
            (o.kind == static_cast<uint8_t>(ScratchOwnerKind::kAs) || o.slotLen > 0u)) {
            continue;
        }
        bool conflict = false;
        o.ranges.ForEach([&](uint64_t olo, uint64_t ohi) {
            if (oldEnd < ohi && olo < newEnd) conflict = true;
        });
        if (!conflict) {
            o.trash.ForEach([&](uint64_t tlo, uint64_t thi) {
                if (oldEnd < thi && tlo < newEnd) conflict = true;
            });
        }
        if (conflict) return true;
    }
    return false;
}

bool ScratchOwnerPresent(const EmuDevice& d, uint64_t ownerCl, uint64_t gen, ScratchOwnerKind kind,
                         uint64_t base) noexcept {
    for (const ScratchOwner& o : d.scratchOwners) {
        if (ScratchOwnerActive(o.ownerCl, o.gen, ownerCl, gen) && o.kind == static_cast<uint8_t>(kind) &&
            o.base == base) {
            return true;
        }
    }
    return false;
}

bool TraceSlotsEnabled() noexcept {
    static const bool enabled = []() noexcept {
        char v[64]{};
        const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_TRACE_SLOTS", v, 63);
        if (n == 0 || n >= 63) return false;
        v[n] = '\0';
        if (std::strcmp(v, "1") == 0) return true;
        return AsciiEqualsIgnoreCase(v, "true") || AsciiEqualsIgnoreCase(v, "on");
    }();
    return enabled;
}

void TraceScratchSlot(uint64_t cl, uint8_t kind, uint64_t base, uint64_t lo, uint64_t hi) {
    const std::string msg = "scratch_slot cl=" + std::to_string(cl) +
                            " kind=" + std::to_string(static_cast<unsigned>(kind)) +
                            " base=" + std::to_string(base) + " lo=" + std::to_string(lo) +
                            " hi=" + std::to_string(hi) +
                            " len=" + std::to_string(hi > lo ? (hi - lo) : 0ull);
    if (mh::CaptureIsEnabled()) Diag("info", msg);
    std::fprintf(stderr, "[mh_slot] %s\n", msg.c_str());
}

void TouchScratchOwner(EmuDevice& d, uint64_t ownerCl, uint64_t gen, ScratchOwnerKind kind,
                       uint64_t base, const ScratchSlotAlloc& alloc) {
    for (ScratchOwner& o : d.scratchOwners) {
        if (!ScratchOwnerActive(o.ownerCl, o.gen, ownerCl, gen) ||
            o.kind != static_cast<uint8_t>(kind) || o.base != base) {
            continue;
        }
        if (kind == ScratchOwnerKind::kFallback && o.slotLen == 0u) {
            o.ranges = SmallRangeList{};
            const uint64_t live[3][2] = {{alloc.idxLo, alloc.idxHi},
                                         {alloc.vtxLo, alloc.vtxHi},
                                         {alloc.extraLo, alloc.extraHi}};
            for (int i = 0; i < 3; ++i) {
                if (live[i][0] < live[i][1]) {
                    o.ranges.PushUnique(live[i][0], live[i][1]);
                    if (TraceSlotsEnabled()) TraceScratchSlot(ownerCl, o.kind, base, live[i][0], live[i][1]);
                }
            }
            o.trash = SmallRangeList{};
            if (alloc.trashLo < alloc.trashHi) o.trash.PushUnique(alloc.trashLo, alloc.trashHi);
            return;
        }
        const uint64_t live[3][2] = {{alloc.idxLo, alloc.idxHi},
                                     {alloc.vtxLo, alloc.vtxHi},
                                     {alloc.extraLo, alloc.extraHi}};
        for (int i = 0; i < 3; ++i) {
            if (live[i][0] < live[i][1] && !o.ranges.Contains({live[i][0], live[i][1]})) {
                o.ranges.PushUnique(live[i][0], live[i][1]);
                if (TraceSlotsEnabled()) TraceScratchSlot(ownerCl, o.kind, base, live[i][0], live[i][1]);
            }
        }
        if (alloc.trashLo < alloc.trashHi && !o.trash.Contains({alloc.trashLo, alloc.trashHi})) {
            o.trash.PushUnique(alloc.trashLo, alloc.trashHi);
        }
        return;
    }
}

bool AllocFallbackBase(EmuDevice& d, uint64_t ownerCl, uint64_t gen, const ScratchSlotAlloc* existing,
                       size_t existingCount, uint64_t usedIdx, uint64_t idxRegion, uint64_t usedVtx,
                       bool indexOnly, bool compacted, uint64_t vertexBytes, uint64_t& outBase) {
    const uint64_t start = d.scratchFallbackStart;
    const uint64_t maxBase = d.scratchBaseMax;
    if (start > maxBase) return false;
    std::vector<ScratchByteRange> obstaclesLive;
    std::vector<ScratchByteRange> obstaclesTrash;
    std::vector<uint64_t> forbidden;
    for (const ScratchOwner& o : d.scratchOwners) {
        if (o.kind != static_cast<uint8_t>(ScratchOwnerKind::kAs) || o.ownerCl == ownerCl) continue;
        forbidden.push_back(o.base);
        o.ranges.ForEach([&](uint64_t lo, uint64_t hi) {
            if (lo < hi) obstaclesLive.push_back(ScratchByteRange{lo, hi});
        });
        o.trash.ForEach([&](uint64_t lo, uint64_t hi) {
            if (lo < hi) obstaclesTrash.push_back(ScratchByteRange{lo, hi});
        });
    }
    for (size_t i = 0; i < existingCount; ++i) {
        const ScratchSlotAlloc& a = existing[i];
        forbidden.push_back(a.baseOffset);
        if (a.idxLo < a.idxHi) obstaclesLive.push_back(ScratchByteRange{a.idxLo, a.idxHi});
        if (a.vtxLo < a.vtxHi) obstaclesLive.push_back(ScratchByteRange{a.vtxLo, a.vtxHi});
        if (a.extraLo < a.extraHi) obstaclesLive.push_back(ScratchByteRange{a.extraLo, a.extraHi});
        if (a.trashLo < a.trashHi) obstaclesTrash.push_back(ScratchByteRange{a.trashLo, a.trashHi});
    }
    uint64_t candidate = 0ull;
    if (!FindFreeScratchBase(obstaclesLive.empty() ? nullptr : obstaclesLive.data(), obstaclesLive.size(),
                             obstaclesTrash.empty() ? nullptr : obstaclesTrash.data(),
                             obstaclesTrash.size(), forbidden.empty() ? nullptr : forbidden.data(),
                             forbidden.size(), start, maxBase, d.scratchTotalBytes, usedIdx, idxRegion,
                             usedVtx, indexOnly, compacted, vertexBytes, candidate)) {
        return false;
    }
    ScratchSlotAlloc validation{};
    if (!TryAllocScratchAtBase(existing, existingCount, nullptr, 0u, 0u, candidate, d.scratchTotalBytes,
                               usedIdx, idxRegion, usedVtx, indexOnly, compacted, vertexBytes,
                               validation)) {
        return false;
    }
    ScratchOwner o;
    o.ownerCl = ownerCl;
    o.gen = gen;
    o.kind = static_cast<uint8_t>(ScratchOwnerKind::kFallback);
    o.base = candidate;
    o.fence = 0ull;
    PushScratchOwner(d, std::move(o));
    outBase = candidate;
    return true;
}

bool EnsureClAsOwner(EmuDevice& d, track::ClState& s) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFenceWaitBudgetMs);
    for (;;) {
        DrainScratchOwners(d);
        const uint64_t gen = s.emuScratchGen;
        for (const ScratchOwner& o : d.scratchOwners) {
            if (o.kind == static_cast<uint8_t>(ScratchOwnerKind::kAs) &&
                ScratchOwnerActive(o.ownerCl, o.gen, s.id, gen)) {
                s.emuScratchAsOwned = true;
                s.emuScratchHasOwner = true;
                return true;
            }
        }
        bool blocked = false;
        bool hasUnsubmittedBlocker = false;
        bool hasSubmittedBlocker = false;
        uint64_t minFv = 0;
        for (const ScratchOwner& o : d.scratchOwners) {
            if (o.ownerCl == s.id) continue;
            blocked = true;
            if (o.fence == 0ull) {
                hasUnsubmittedBlocker = true;
            } else {
                if (!hasSubmittedBlocker || o.fence < minFv) minFv = o.fence;
                hasSubmittedBlocker = true;
            }
        }
        if (!blocked) {
            ScratchOwner o;
            o.ownerCl = s.id;
            o.gen = gen;
            o.kind = static_cast<uint8_t>(ScratchOwnerKind::kAs);
            o.base = 0ull;
            o.fence = 0ull;
            o.ranges.PushUnique(0ull, static_cast<uint64_t>(kScratchTotal));
            PushScratchOwner(d, std::move(o));
            s.emuScratchAsOwned = true;
            s.emuScratchHasOwner = true;
            if (TraceSlotsEnabled()) {
                TraceScratchSlot(s.id, static_cast<uint8_t>(ScratchOwnerKind::kAs), 0ull, 0ull,
                                 static_cast<uint64_t>(kScratchTotal));
            }
            return true;
        }
        if (hasUnsubmittedBlocker) return false;
        if (!hasSubmittedBlocker) return false;
        const uint64_t completed = CompletedDeviceFence(d);
        if (minFv <= completed) continue;
        if (std::chrono::steady_clock::now() >= deadline || !WaitDeviceFenceAtLeast(d, minFv, deadline)) {
            return false;
        }
    }
}

enum class ScratchAllocError : uint8_t { kOk = 0, kBatchFull, kOccupied, kInfeasible };

bool FallbackBaseFeasible(const EmuDevice& d, uint64_t usedIdx, uint64_t idxRegion, uint64_t usedVtx,
                          bool indexOnly, bool compacted, uint64_t vertexBytes) noexcept {
    uint64_t base = 0;
    return FindFreeScratchBase(nullptr, 0u, nullptr, 0u, nullptr, 0u, d.scratchFallbackStart,
                               d.scratchBaseMax, d.scratchTotalBytes, usedIdx, idxRegion, usedVtx,
                               indexOnly, compacted, vertexBytes, base);
}

ScratchAllocError AllocDedicatedIndexOnlyBase(EmuDevice& d, track::ClState& s, uint64_t usedIdxBytes,
                                              uint64_t idxRegion, bool compacted, uint64_t vertexBytes,
                                              ScratchSlotAlloc& out) {
    out = ScratchSlotAlloc{};
    const uint32_t slot = static_cast<uint32_t>(s.pendingAllocs.size());
    uint64_t base = 0;
    if (!AllocFallbackBase(d, s.id, s.emuScratchGen, s.pendingAllocs.data(), s.pendingAllocs.size(),
                           usedIdxBytes, idxRegion, 0ull, true, compacted, vertexBytes, base)) {
        return FallbackBaseFeasible(d, usedIdxBytes, idxRegion, 0ull, true, compacted, vertexBytes)
                   ? ScratchAllocError::kOccupied
                   : ScratchAllocError::kInfeasible;
    }
    if (!TryAllocScratchAtBase(s.pendingAllocs.data(), s.pendingAllocs.size(), nullptr, 0u, slot, base,
                               d.scratchTotalBytes, usedIdxBytes, idxRegion, 0ull, true, compacted,
                               vertexBytes, out)) {
        return ScratchAllocError::kInfeasible;
    }
    TouchScratchOwner(d, s.id, s.emuScratchGen, ScratchOwnerKind::kFallback, base, out);
    s.emuScratchHasOwner = true;
    return ScratchAllocError::kOk;
}

bool ScratchRangeConflictsAllocs(const std::vector<ScratchSlotAlloc>& allocs, uint64_t lo,
                                 uint64_t hi) noexcept {
    if (lo >= hi) return false;
    for (const ScratchSlotAlloc& a : allocs) {
        const uint64_t live[3][2] = {{a.idxLo, a.idxHi}, {a.vtxLo, a.vtxHi}, {a.extraLo, a.extraHi}};
        for (int i = 0; i < 3; ++i) {
            if (live[i][0] < live[i][1] && lo < live[i][1] && live[i][0] < hi) return true;
        }
        if (a.trashLo < a.trashHi && lo < a.trashHi && a.trashLo < hi) return true;
    }
    return false;
}

ScratchAllocError AllocClScratchItemAttempt(EmuDevice& d, track::ClState& s, bool isFast,
                                            uint64_t usedIdxBytes, uint64_t idxRegion,
                                            uint64_t usedVtxBytes, bool compacted, uint64_t vertexBytes,
                                            ScratchSlotAlloc& out) {
    out = ScratchSlotAlloc{};
    if (usedIdxBytes == 0ull || usedIdxBytes > kScratchCapBytes) return ScratchAllocError::kInfeasible;
    if (ScratchBatchFull(s.pendingAllocs.size(), d.scratchRingSlots)) return ScratchAllocError::kBatchFull;
    if (isFast) {
        const uint32_t run = ScratchSlotRunLen(usedIdxBytes);
        const uint32_t slotCount = d.scratchFastSlotCount;
        if (run == 0u || static_cast<size_t>(slotCount) > kScratchFastBitmapWords * 64u) {
            return ScratchAllocError::kInfeasible;
        }
        if (d.scratchAsOwnerCount > 0u) {
            for (const ScratchOwner& o : d.scratchOwners) {
                if (o.kind == static_cast<uint8_t>(ScratchOwnerKind::kAs) && o.ownerCl != s.id) {
                    return ScratchAllocError::kOccupied;
                }
            }
        }
        if (run > slotCount) {
            return AllocDedicatedIndexOnlyBase(d, s, usedIdxBytes, idxRegion, compacted, vertexBytes, out);
        }
        const bool hasForeignFast = HasForeignFastConflictOwner(d, s.id);
        const uint64_t gen = s.emuScratchGen;
        if (s.emuScratchSlotRunsGen != gen) {
            s.emuScratchSlotRuns.clear();
            s.emuScratchSlotRunsGen = gen;
            s.emuScratchSlotReuseCursor = 0;
        }
        if (s.pendingAllocs.empty()) s.emuScratchSlotReuseCursor = 0;
        const bool hasNonfastPending = s.emuPendingHasNonfastAlloc;
        if (!hasNonfastPending && vertexBytes <= 16ull) {
            const size_t cursor0 = s.emuScratchSlotReuseCursor;
            size_t search = cursor0;
            for (;;) {
                const int idx = ScratchFastReuseRunIndex(
                    s.emuScratchSlotRuns.data(), s.emuScratchSlotRuns.size(), search, run, slotCount,
                    d.scratchFastUsed, kScratchFastBitmapWords);
                if (idx < 0) break;
                const ScratchSlotRun rr = s.emuScratchSlotRuns[static_cast<size_t>(idx)];
                const uint64_t base = static_cast<uint64_t>(rr.start) * kScratchFastSlotStride;
                ScratchSlotAlloc alloc{};
                if (!TryAllocScratchAtBase(nullptr, 0u, nullptr, 0u, rr.start, base, d.scratchTotalBytes,
                                           usedIdxBytes, idxRegion, 0ull, true, compacted, vertexBytes,
                                           alloc)) {
                    search = static_cast<size_t>(idx) + 1u;
                    continue;
                }
                if (hasForeignFast && ScratchAllocConflictsOwners(d, s.id, alloc)) {
                    search = static_cast<size_t>(idx) + 1u;
                    continue;
                }
                s.emuScratchSlotReuseCursor = static_cast<size_t>(idx) + 1u;
                s.emuScratchHasOwner = true;
                s.emuScratchFastSlot = rr.start;
                s.emuScratchFastOwnerGen = gen;
                if (TraceSlotsEnabled()) {
                    const uint8_t kind = rr.len == 1u
                                             ? static_cast<uint8_t>(ScratchOwnerKind::kFast)
                                             : static_cast<uint8_t>(ScratchOwnerKind::kFallback);
                    const uint64_t runEnd = base + static_cast<uint64_t>(rr.len) * kScratchFastSlotStride;
                    TraceScratchSlot(s.id, kind, base, base, runEnd);
                }
                out = alloc;
                return ScratchAllocError::kOk;
            }
            bool hasGrow = false;
            size_t growIdx = 0;
            ScratchSlotAlloc growAlloc{};
            uint32_t growNewLen = 0;
            uint32_t growOldLen = 0;
            for (size_t idx = cursor0; idx < s.emuScratchSlotRuns.size(); ++idx) {
                const ScratchSlotRun rr = s.emuScratchSlotRuns[idx];
                if (rr.len >= run) continue;
                uint32_t newLen = 0;
                if (!ScratchFastGrowRunLen(d.scratchFastUsed, kScratchFastBitmapWords, slotCount,
                                           rr.start, rr.len, run, newLen)) {
                    continue;
                }
                const uint64_t base = static_cast<uint64_t>(rr.start) * kScratchFastSlotStride;
                ScratchSlotAlloc alloc{};
                if (!TryAllocScratchAtBase(s.pendingAllocs.data(), s.pendingAllocs.size(), nullptr, 0u,
                                           rr.start, base, d.scratchTotalBytes, usedIdxBytes, idxRegion,
                                           0ull, true, compacted, vertexBytes, alloc)) {
                    continue;
                }
                const uint64_t oldEnd = base + static_cast<uint64_t>(rr.len) * kScratchFastSlotStride;
                const uint64_t newEnd = base + static_cast<uint64_t>(newLen) * kScratchFastSlotStride;
                if (hasForeignFast &&
                    ScratchAllocConflictsLegacyOrForeign(d, s.id, alloc, ~size_t{0})) {
                    continue;
                }
                if (ScratchExtensionConflictsOwners(d, s.id, ~size_t{0}, oldEnd, newEnd)) continue;
                if (ScratchRangeConflictsAllocs(s.pendingAllocs, oldEnd, newEnd)) continue;
                const bool replace = !hasGrow || rr.len > growOldLen;
                if (replace) {
                    hasGrow = true;
                    growIdx = idx;
                    growAlloc = alloc;
                    growNewLen = newLen;
                    growOldLen = rr.len;
                }
            }
            if (hasGrow) {
                const ScratchSlotRun rr = s.emuScratchSlotRuns[growIdx];
                for (size_t oi = 0; oi < d.scratchOwners.size(); ++oi) {
                    ScratchOwner& o = d.scratchOwners[oi];
                    if (ScratchOwnerActive(o.ownerCl, o.gen, s.id, gen) && o.slotStart == rr.start &&
                        o.slotLen == rr.len) {
                        const uint64_t base = static_cast<uint64_t>(rr.start) * kScratchFastSlotStride;
                        const uint64_t oldEnd = base + static_cast<uint64_t>(rr.len) * kScratchFastSlotStride;
                        const uint64_t newEnd =
                            base + static_cast<uint64_t>(growNewLen) * kScratchFastSlotStride;
                        ScratchFastBitmapMark(d.scratchFastUsed, kScratchFastBitmapWords,
                                              rr.start + rr.len, growNewLen - rr.len);
                        o.slotLen = growNewLen;
                        o.ranges.ExtendExact(base, oldEnd, newEnd);
                        s.emuScratchSlotRuns[growIdx] = ScratchSlotRun{rr.start, growNewLen};
                        s.emuScratchSlotReuseCursor = growIdx + 1u;
                        s.emuScratchHasOwner = true;
                        s.emuScratchFastSlot = rr.start;
                        s.emuScratchFastOwnerGen = gen;
                        if (TraceSlotsEnabled()) TraceScratchSlot(s.id, o.kind, base, base, newEnd);
                        out = growAlloc;
                        return ScratchAllocError::kOk;
                    }
                }
            }
        }
        uint32_t hint = d.scratchFastScanHint % slotCount;
        const uint32_t origHint = hint;
        bool wrapped = origHint == 0u;
        for (;;) {
            uint32_t start = 0;
            const bool found = ScratchFastBitmapFindRun(d.scratchFastUsed, kScratchFastBitmapWords,
                                                        slotCount, hint, run, start);
            if (!found) {
                if (!wrapped) {
                    hint = 0u;
                    wrapped = true;
                    continue;
                }
                return ScratchAllocError::kOccupied;
            }
            const uint64_t base = static_cast<uint64_t>(start) * kScratchFastSlotStride;
            const ScratchSlotAlloc* existing = s.pendingAllocs.empty() ? nullptr : s.pendingAllocs.data();
            ScratchSlotAlloc alloc{};
            if (!TryAllocScratchAtBase(existing, s.pendingAllocs.size(), nullptr, 0u, start, base,
                                       d.scratchTotalBytes, usedIdxBytes, idxRegion, 0ull, true,
                                       compacted, vertexBytes, alloc)) {
                if (!s.pendingAllocs.empty() &&
                    TryAllocScratchAtBase(nullptr, 0u, nullptr, 0u, start, base, d.scratchTotalBytes,
                                          usedIdxBytes, idxRegion, 0ull, true, compacted, vertexBytes,
                                          alloc)) {
                    hint = start + 1u;
                    if (hint >= slotCount) {
                        if (!wrapped) {
                            hint = 0u;
                            wrapped = true;
                            continue;
                        }
                        return ScratchAllocError::kOccupied;
                    }
                    continue;
                }
                return ScratchAllocError::kInfeasible;
            }
            if (hasForeignFast && ScratchAllocConflictsOwners(d, s.id, alloc)) {
                hint = start + 1u;
                if (hint >= slotCount) {
                    if (!wrapped) {
                        hint = 0u;
                        wrapped = true;
                        continue;
                    }
                    return ScratchAllocError::kOccupied;
                }
                continue;
            }
            ScratchFastBitmapMark(d.scratchFastUsed, kScratchFastBitmapWords, start, run);
            d.scratchFastScanHint = (start + run >= slotCount) ? 0u : (start + run);
            const uint8_t kind = run == 1u ? static_cast<uint8_t>(ScratchOwnerKind::kFast)
                                           : static_cast<uint8_t>(ScratchOwnerKind::kFallback);
            const uint64_t runEnd = base + static_cast<uint64_t>(run) * kScratchFastSlotStride;
            ScratchOwner o;
            o.ownerCl = s.id;
            o.gen = gen;
            o.kind = kind;
            o.base = base;
            o.fence = 0ull;
            o.slotStart = start;
            o.slotLen = run;
            o.ranges.PushUnique(base, runEnd);
            const uint64_t live[3][2] = {{alloc.idxLo, alloc.idxHi},
                                         {alloc.vtxLo, alloc.vtxHi},
                                         {alloc.extraLo, alloc.extraHi}};
            for (int i = 0; i < 3; ++i) {
                if (live[i][0] < live[i][1] && !(live[i][0] >= base && live[i][1] <= runEnd)) {
                    o.ranges.PushUnique(live[i][0], live[i][1]);
                }
            }
            o.trash.PushUnique(alloc.trashLo, alloc.trashHi);
            PushScratchOwner(d, std::move(o));
            s.emuScratchSlotRuns.push_back(ScratchSlotRun{start, run});
            s.emuScratchSlotReuseCursor = s.emuScratchSlotRuns.size();
            s.emuScratchHasOwner = true;
            s.emuScratchFastSlot = start;
            s.emuScratchFastOwnerGen = gen;
            if (TraceSlotsEnabled()) TraceScratchSlot(s.id, kind, base, base, runEnd);
            out = alloc;
            return ScratchAllocError::kOk;
        }
    }

    DrainScratchOwners(d);
    const uint64_t baseIdx = static_cast<uint64_t>(s.pendingAllocs.size());
    if (baseIdx < s.emuScratchFallbackBases.size()) {
        const uint64_t base = s.emuScratchFallbackBases[static_cast<size_t>(baseIdx)];
        ScratchSlotAlloc alloc{};
        if (TryAllocScratchAtBase(s.pendingAllocs.data(), s.pendingAllocs.size(), nullptr, 0u,
                                  static_cast<uint32_t>(baseIdx), base, d.scratchTotalBytes,
                                  usedIdxBytes, idxRegion, usedVtxBytes, false, compacted, vertexBytes,
                                  alloc)) {
            if (!ScratchAllocConflictsForeignAs(d, s.id, alloc)) {
                TouchScratchOwner(d, s.id, s.emuScratchGen, ScratchOwnerKind::kFallback, base, alloc);
                s.emuScratchHasOwner = true;
                out = alloc;
                return ScratchAllocError::kOk;
            }
        }
    }
    uint64_t newBase = 0ull;
    if (!AllocFallbackBase(d, s.id, s.emuScratchGen, s.pendingAllocs.data(), s.pendingAllocs.size(),
                           usedIdxBytes, idxRegion, usedVtxBytes, false, compacted, vertexBytes,
                           newBase)) {
        return FallbackBaseFeasible(d, usedIdxBytes, idxRegion, usedVtxBytes, false, compacted,
                                    vertexBytes)
                   ? ScratchAllocError::kOccupied
                   : ScratchAllocError::kInfeasible;
    }
    ScratchSlotAlloc alloc{};
    if (!TryAllocScratchAtBase(s.pendingAllocs.data(), s.pendingAllocs.size(), nullptr, 0u,
                               static_cast<uint32_t>(baseIdx), newBase, d.scratchTotalBytes,
                               usedIdxBytes, idxRegion, usedVtxBytes, false, compacted, vertexBytes,
                               alloc)) {
        return ScratchAllocError::kInfeasible;
    }
    TouchScratchOwner(d, s.id, s.emuScratchGen, ScratchOwnerKind::kFallback, newBase, alloc);
    s.emuScratchHasOwner = true;
    if (baseIdx < s.emuScratchFallbackBases.size()) {
        s.emuScratchFallbackBases[static_cast<size_t>(baseIdx)] = newBase;
    } else {
        s.emuScratchFallbackBases.push_back(newBase);
    }
    out = alloc;
    return ScratchAllocError::kOk;
}

bool AllocClScratchItem(EmuDevice& d, track::ClState& s, bool isFast, uint64_t usedIdxBytes,
                        uint64_t idxRegion, uint64_t usedVtxBytes, bool compacted, uint64_t vertexBytes,
                        ScratchSlotAlloc& out) {
    out = ScratchSlotAlloc{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFenceWaitBudgetMs);
    for (;;) {
        const ScratchAllocError err = AllocClScratchItemAttempt(
            d, s, isFast, usedIdxBytes, idxRegion, usedVtxBytes, compacted, vertexBytes, out);
        if (err == ScratchAllocError::kOk) return true;
        if (err == ScratchAllocError::kBatchFull) return false;
        if (err == ScratchAllocError::kInfeasible) {
            NoteScratchClamped("infeasible", usedIdxBytes);
            RecordScratchAllocDiag(d, usedIdxBytes);
            return false;
        }
        DrainScratchOwners(d);
        const uint64_t completed = CompletedDeviceFence(d);
        if (std::chrono::steady_clock::now() >= deadline) {
            RecordScratchAllocDiag(d, usedIdxBytes);
            return false;
        }
        uint64_t target = 0;
        if (!MinInflightScratchFence(d, completed, target) || target <= completed) {
            RecordScratchAllocDiag(d, usedIdxBytes);
            return false;
        }
        if (!WaitDeviceFenceAtLeast(d, target, deadline)) {
            RecordScratchAllocDiag(d, usedIdxBytes);
            return false;
        }
    }
}

bool AllocClScratchItem(EmuDevice& d, track::ClState& s, bool isFast, uint64_t usedIdxBytes,
                        uint64_t idxRegion, uint64_t usedVtxBytes, ScratchSlotAlloc& out) {
    return AllocClScratchItem(d, s, isFast, usedIdxBytes, idxRegion, usedVtxBytes, false, 16ull, out);
}

void ReleaseScratchOwnersUnsubmitted(EmuDevice& d, uint64_t ownerCl) {
    const size_t removed = RemoveScratchOwnersWhere(d, [ownerCl](const ScratchOwner& o) noexcept {
        return ScratchOwnerShouldReleaseUnsubmitted(o.ownerCl, o.fence, ownerCl);
    });
    if (removed != 0u) {
        uint32_t submitted = 0;
        for (const ScratchOwner& o : d.scratchOwners) {
            if (o.fence != 0ull) ++submitted;
        }
        d.scratchSubmittedOwners = submitted;
    }
}
// Hotfix v0.10.8 (paridad Rust v0.10.8 engine.rs):
//  - `slot_suffix` helpers de VA/puntero por slot global sobre multiples
//    bloques de 4096 slots.
//  - refresh_topo_retire: sync de invalidaciones globales + drain con el
//    completed value de la fence dedicada del TopologyCache (topoFence).
inline UINT* UploadSlotPtr(const EmuDevice& d, uint32_t slot) noexcept {
    const uint32_t block = slot / kUploadSlotsPerBlock;
    const uint32_t local = slot % kUploadSlotsPerBlock;
    if (block >= d.uploadBlocks.size()) return nullptr;
    UINT* base = d.uploadBlocks[block].ptr;
    return base ? base + static_cast<size_t>(local) * kUploadSlotU32s : nullptr;
}

inline uint64_t UploadSlotVa(const EmuDevice& d, uint32_t slot) noexcept {
    const uint32_t block = slot / kUploadSlotsPerBlock;
    const uint32_t local = slot % kUploadSlotsPerBlock;
    if (block >= d.uploadBlocks.size()) return 0ull;
    return static_cast<uint64_t>(d.uploadBlocks[block].va) +
           static_cast<uint64_t>(local) * kUploadSlotBytes;
}

// Crea un bloque del upload ring (4096 slots x 256 B) persistente y mapeado.
bool CreateUploadBlock(EmuDevice& d, const EmuClOps& ops, uint32_t blockIdx, std::wstring* failReason) noexcept {
    try {
        if (!d.dev || !ops.createBuffer) {
            if (failReason) *failReason = L"upload_create_failed";
            return false;
        }
        ID3D12Resource* rawUpload = nullptr;
        const HRESULT hr = ops.createBuffer(
            d.dev.Get(), D3D12_HEAP_TYPE_UPLOAD,
            static_cast<UINT64>(kUploadSlotsPerBlock) * static_cast<UINT64>(kUploadSlotBytes),
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &rawUpload);
        if (FAILED(hr) || !rawUpload) {
            if (rawUpload) rawUpload->Release();
            if (failReason) *failReason = L"upload_create_failed";
            return false;
        }
        UploadBlock block;
        block.resource.Attach(rawUpload);
        wchar_t name[64];
        swprintf_s(name, L"mesh_hybrid upload dims #%u", blockIdx);
        block.resource->SetName(name);
        block.va = block.resource->GetGPUVirtualAddress();
        D3D12_RANGE none{0, 0};
        void* mapped = nullptr;
        const HRESULT mhr = block.resource->Map(0, &none, &mapped);
        if (FAILED(mhr) || !mapped) {
            if (failReason) *failReason = L"upload_map_failed";
            return false;
        }
        block.ptr = static_cast<UINT*>(mapped);
        if (block.va == 0ull) {
            block.resource->Unmap(0, nullptr);
            block.ptr = nullptr;
            if (failReason) *failReason = L"upload_create_failed";
            return false;
        }
        d.uploadBlocks.push_back(std::move(block));
        return true;
    } catch (...) {
        if (failReason) *failReason = L"upload_create_failed";
        return false;
    }
}

// Una pasada de reserva: escanea bloques existentes y crece hasta el tope.
uint64_t ReserveUploadSlotsOnceLocked(EmuDevice& d, track::ClState& s, uint64_t want,
                                      const EmuClOps& ops) {
    if (want == 0ull) return 0ull;
    const uint64_t completed = d.fence ? d.fence->GetCompletedValue() : 0ull;
    uint64_t accepted = ReserveUploadRingExisting(d.slotPending, d.slotReservaId, d.cursor, d.reservaIdNext,
                                                  want, completed, s.emuUploadSlots);
    if (accepted >= want) return accepted;
    const UploadGrowthPlan plan = PlanUploadGrowth(d.uploadBlocks.size(), kUploadSlotsPerBlock,
                                                   kUploadMaxBlocks, accepted, want);
    if (plan.newBlocks == 0 || !ops.createBuffer) return accepted;
    for (size_t i = 0; i < plan.newBlocks; ++i) {
        const uint32_t nextIdx = static_cast<uint32_t>(d.uploadBlocks.size());
        if (!CreateUploadBlock(d, ops, nextIdx, nullptr)) break;
        const size_t totalSlots = d.uploadBlocks.size() * kUploadSlotsPerBlock;
        try {
            d.slotPending.resize(totalSlots, 0ull);
            d.slotReservaId.resize(totalSlots, 0ull);
        } catch (...) {
            break;
        }
    }
    const uint64_t more = ReserveUploadRingExisting(d.slotPending, d.slotReservaId, d.cursor,
                                                    d.reservaIdNext, want - accepted, completed,
                                                    s.emuUploadSlots);
    accepted += more;
    return accepted;
}

// Reserva hasta `want` slots del upload ring multi-bloque (bloques nuevos bajo
// demanda hasta 32), con espera acotada sobre la fence del slot en vuelo mas
// antiguo cuando solo slots submitted bloquean. Requiere uploadMu tomado.
uint64_t ReserveUploadSlotsLocked(EmuDevice& d, track::ClState& s, uint64_t want, const EmuClOps& ops) {
    if (want == 0ull) return 0ull;
    uint64_t accepted = 0ull;
    bool haveDeadline = false;
    auto deadline = std::chrono::steady_clock::time_point{};
    for (;;) {
        const uint64_t remaining = want - accepted;
        const uint64_t more = ReserveUploadSlotsOnceLocked(d, s, remaining, ops);
        accepted += more;
        if (accepted >= want) return accepted;
        const uint64_t totalSlots =
            static_cast<uint64_t>(d.uploadBlocks.size()) * static_cast<uint64_t>(kUploadSlotsPerBlock);
        if (accepted == 0ull && want > totalSlots) return accepted;
        const uint64_t completed = d.fence ? d.fence->GetCompletedValue() : 0ull;
        uint64_t minFv = 0;
        if (!MinInflightUploadFence(d.slotPending.data(), d.slotPending.size(), completed, minFv)) {
            return accepted;
        }
        if (!haveDeadline) {
            deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFenceWaitBudgetMs);
            haveDeadline = true;
        }
        if (!WaitDeviceFenceAtLeast(d, minFv, deadline)) return accepted;
    }
}

// Libera reservas del upload ring anadidas desde `from` en s.emuUploadSlots.
// Requiere uploadMu tomado.
void ReleaseUploadSlotsFromLocked(EmuDevice& d, track::ClState& s, size_t from) noexcept {
    if (from >= s.emuUploadSlots.size()) return;
    for (size_t i = from; i < s.emuUploadSlots.size(); ++i) {
        const UploadSlotRef& r = s.emuUploadSlots[i];
        (void)ReleaseReservedUploadSlot(r.slot, r.reservaId, d.slotPending, d.slotReservaId);
    }
    s.emuUploadSlots.resize(from);
}

// Hotfix v0.10.9 (paridad Rust upload_shrink_cb_plan): sube cada RootArg::
// Consts de un root param convertido a CBV (gfx_cbv_shrink) a un slot DEDICADO
// 256B-aligned del upload ring (inmutable hasta el fence) y devuelve pares
// (gfx_idx, VA). Devuelve nullopt si no hay slots/fallo. Requiere recordMu
// tomado. Toma uploadMu internamente.
std::optional<std::vector<std::pair<uint32_t, uint64_t>>> UploadShrinkCbPlan(
    EmuDevice& d, track::ClState& s, const EmuClOps& ops, const track::BindState& bs,
    const std::vector<int32_t>* map, const std::vector<std::pair<uint32_t, uint32_t>>& shrink) {
    if (shrink.empty()) return std::vector<std::pair<uint32_t, uint64_t>>{};
    const std::vector<int32_t> emptyMap;
    const std::vector<int32_t>& effMap = map ? *map : emptyMap;
    const std::vector<ShrinkConstPayload> payloads = PlanShrinkConstPayloads(bs, effMap, shrink);
    if (payloads.empty()) return std::vector<std::pair<uint32_t, uint64_t>>{};
    std::lock_guard<std::mutex> ul(d.uploadMu);
    // Drop cache entries whose slot was released/submitted/recycled.
    s.emuShrinkCbCache.erase(
        std::remove_if(s.emuShrinkCbCache.begin(), s.emuShrinkCbCache.end(),
                       [&d](const track::ShrinkCbCacheEntry& e) {
                           const size_t idx = e.slot;
                           return idx >= d.slotPending.size() ||
                                  d.slotPending[idx] != kUploadSlotReserved ||
                                  idx >= d.slotReservaId.size() ||
                                  d.slotReservaId[idx] != e.reservaId;
                       }),
        s.emuShrinkCbCache.end());
    auto matches = [](const track::ShrinkCbCacheEntry& e, uint32_t gfxIdx, uint32_t numDwords,
                      const std::vector<UINT>* vals) {
        if (e.gfxIdx != gfxIdx || e.numDwords != numDwords) return false;
        const size_t n = (numDwords < 64u ? static_cast<size_t>(numDwords) : 64u);
        if (e.vals.size() != n) return false;
        for (size_t j = 0; j < n; ++j) {
            const uint32_t v = (vals && j < vals->size()) ? (*vals)[j] : 0u;
            if (e.vals[j] != v) return false;
        }
        return true;
    };
    std::vector<std::pair<uint32_t, uint64_t>> vas;
    vas.reserve(payloads.size());
    std::vector<size_t> missIndices;
    for (size_t pi = 0; pi < payloads.size(); ++pi) {
        const ShrinkConstPayload& p = payloads[pi];
        const std::vector<UINT>* vals = nullptr;
        if (p.origIdx < bs.args.size() && bs.args[p.origIdx].kind == track::RootArg::Consts) {
            vals = &bs.args[p.origIdx].consts;
        }
        bool found = false;
        for (const auto& e : s.emuShrinkCbCache) {
            if (matches(e, p.gfxIdx, p.numDwords, vals)) {
                vas.emplace_back(p.gfxIdx, e.va);
                found = true;
                break;
            }
        }
        if (!found) {
            vas.emplace_back(p.gfxIdx, 0ull);
            missIndices.push_back(pi);
        }
    }
    if (missIndices.empty()) return vas;
    const size_t before = s.emuUploadSlots.size();
    const uint64_t want = static_cast<uint64_t>(missIndices.size());
    const uint64_t accepted = ReserveUploadSlotsLocked(d, s, want, ops);
    if (accepted < want) {
        ReleaseUploadSlotsFromLocked(d, s, before);
        return std::nullopt;
    }
    struct NewEntry {
        track::ShrinkCbCacheEntry e;
        size_t payloadIdx = 0;
    };
    std::vector<NewEntry> newEntries;
    newEntries.reserve(missIndices.size());
    for (size_t k = 0; k < missIndices.size(); ++k) {
        const size_t pi = missIndices[k];
        const ShrinkConstPayload& p = payloads[pi];
        const UploadSlotRef& reserved = s.emuUploadSlots[before + k];
        const uint32_t slot = reserved.slot;
        const uint64_t slotVa = UploadSlotVa(d, slot);
        UINT* ptr = UploadSlotPtr(d, slot);
        if (slotVa == 0ull || !ptr) {
            ReleaseUploadSlotsFromLocked(d, s, before);
            return std::nullopt;
        }
        const std::vector<UINT>* vals = nullptr;
        if (p.origIdx < bs.args.size() && bs.args[p.origIdx].kind == track::RootArg::Consts) {
            vals = &bs.args[p.origIdx].consts;
        }
        const size_t n = (p.numDwords < 64u ? static_cast<size_t>(p.numDwords) : 64u);
        std::vector<uint32_t> padded(n, 0u);
        for (size_t j = 0; j < n; ++j) {
            padded[j] = (vals && j < vals->size()) ? (*vals)[j] : 0u;
        }
        std::memcpy(reinterpret_cast<uint32_t*>(ptr), padded.data(), n * sizeof(uint32_t));
        vas[pi].second = slotVa;
        track::ShrinkCbCacheEntry ne;
        ne.gfxIdx = p.gfxIdx;
        ne.numDwords = p.numDwords;
        ne.vals = std::move(padded);
        ne.slot = slot;
        ne.reservaId = reserved.reservaId;
        ne.va = slotVa;
        newEntries.push_back(NewEntry{std::move(ne), pi});
    }
    for (auto& ne : newEntries) {
        s.emuShrinkCbCache.erase(
            std::remove_if(s.emuShrinkCbCache.begin(), s.emuShrinkCbCache.end(),
                           [&](const track::ShrinkCbCacheEntry& e) { return e.gfxIdx == ne.e.gfxIdx; }),
            s.emuShrinkCbCache.end());
        s.emuShrinkCbCache.push_back(std::move(ne.e));
    }
    return vas;
}

// Hotfix v0.10.8 (paridad Rust refresh_topo_retire): sincroniza
// invalidaciones globales y drena entradas retiradas cuyo fence por entrada ya
// completo en la fence dedicada del TopologyCache. Requiere recordMu tomado.
inline bool TopoCacheRouteAllowed(bool cacheEnabled, bool enhancedSeen, bool hasFence) noexcept {
    return cacheEnabled && !enhancedSeen && hasFence;
}

inline bool EmuDeviceTopoFenceReady(const EmuDevice& d) noexcept {
    return d.topoFence.Get() != nullptr && !d.topoFenceMissingOverride;
}

inline void RefreshTopoRetire(EmuDevice& d) {
    d.topoCache.SyncGlobalInvalidations();
    if (d.topoCache.PendingReleaseLen() != 0u) {
        d.topoFenceQueries.fetch_add(1, std::memory_order_relaxed);
        const uint64_t completed = d.topoFence ? d.topoFence->GetCompletedValue() : 0ull;
        (void)d.topoCache.DrainReleased(completed);
    }
}


static void LogTopoResolvedClamped(uint32_t resolved, uint32_t maxIndices);

struct ProfSampleRef {
    uint32_t slot = 0;
    ID3D12QueryHeap* heap = nullptr;
    ID3D12Resource* readback = nullptr;
};

// Reserva un slot de timestamp para una muestra (solo con el flag activo).
// Con MESH_HYBRID_PROFILE_GPU apagado retorna false sin tocar dispositivo/ops.
bool BeginProfSample(EmuDevice& d, const EmuClOps& ops, ProfSampleRef& out) noexcept {
    if (!ProfileGpuEnabled()) return false;
    if (!ops.createBuffer || !ops.endQuery || !ops.resolveQueryData) return false;
    try {
        if (!d.profiler.ensureInit(d.dev.Get(), ops.createBuffer)) return false;
        if (!d.profiler.heap || !d.profiler.readback) return false;
        if (!d.profiler.allocSlot(out.slot)) return false;
    } catch (...) {
        return false;
    }
    out.heap = d.profiler.heap.Get();
    out.readback = d.profiler.readback.Get();
    return out.heap && out.readback;
}

inline void EmitProfTimestamp(const EmuClOps& ops, ID3D12GraphicsCommandList* cl, const ProfSampleRef& prof,
                              uint32_t indexInSample) noexcept {
    ops.endQuery(cl, prof.heap, D3D12_QUERY_TYPE_TIMESTAMP, prof.slot * kProfTimestampsPerSample + indexInSample);
}

inline void FinishProfSample(const EmuClOps& ops, ID3D12GraphicsCommandList* cl, track::ClState& s,
                             const ProfSampleRef& prof, uint32_t nx, uint32_t ny, uint32_t nz,
                             bool fused) noexcept {
    const uint32_t baseQ = prof.slot * kProfTimestampsPerSample;
    ops.endQuery(cl, prof.heap, D3D12_QUERY_TYPE_TIMESTAMP, baseQ + 3u);
    ops.resolveQueryData(cl, prof.heap, D3D12_QUERY_TYPE_TIMESTAMP, baseQ, kProfTimestampsPerSample,
                         prof.readback, static_cast<uint64_t>(baseQ) * 8ull);
    track::ClState::ProfSample sample{};
    sample.slot = prof.slot;
    sample.nx = nx;
    sample.ny = ny;
    sample.nz = nz;
    sample.fused = fused;
    s.profSamples.push_back(sample);
}

struct DevState {
    std::mutex mu;
    std::unordered_map<void*, std::shared_ptr<EmuDevice>> map;
};
DevState& DevS() { return *LeakedState<DevState>(); }

constexpr D3D12_RESOURCE_STATES kScratchRead = kEmuScratchRead;
static_assert(kScratchRead == (D3D12_RESOURCE_STATE_INDEX_BUFFER |
                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                               D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
                               D3D12_RESOURCE_STATE_COPY_SOURCE),
              "kScratchRead debe ser INDEX_BUFFER|PIXEL|NON_PIXEL|INDIRECT_ARGUMENT|COPY_SOURCE");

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
LogThrottle g_indirectCompactedPrefixLog;
LogThrottle g_countPrepFailLog;
LogThrottle g_topoCacheLog;
LogThrottle g_topoCompactorFailLog;
LogThrottle g_topoPartialLog;
LogThrottle g_topoRbFullLog;
LogThrottle g_topoRbStaleLog;
LogThrottle g_topoSignalFailLog;
// Hotfix v0.10.5 (paridad Rust v0.10.6): fail-safe Enhanced Barriers, plan de
// miss invalido y clamp de resolved_index_count.
LogThrottle g_topoEnhancedBarrierLog;
LogThrottle g_topoPlanSkipLog;
LogThrottle g_topoResolvedClampLog;
LogThrottle g_topoBudgetLog;
LogThrottle g_topoNoFenceLog;
// Contador monotono de eventos topo_cache (sufijo seq= bajo captura para que
// el dedupe interno de DiagLog no suprima eventos identicos).
std::atomic<uint64_t> g_topoCacheSeq{0};

static void LogTopoResolvedClamped(uint32_t resolved, uint32_t maxIndices) {
    if (g_topoResolvedClampLog.Allow()) {
        mh::DiagLog("warn", std::string("emu: TopologyCache resolved_index_count fuera de rango (resolved=") +
                                std::to_string(resolved) + " max=" + std::to_string(maxIndices) +
                                "); se usa max_indices");
    }
}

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

std::string Hex32(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%x", static_cast<unsigned>(v));
    return std::string(b);
}

// Hito 6 (Objetivo 2): MESH_HYBRID_AUTO_FAST activo por defecto ("0" lo
// desactiva; vacio/ausente/1 => ON). Se cachea una vez y se registra
// auto_fast=1/0.
std::atomic<int> g_autoFastOverride{-1};

bool AutoFastEnabled() noexcept {
    const int ov = g_autoFastOverride.load(std::memory_order_acquire);
    if (ov >= 0) return ov != 0;
    static std::atomic<int> cached{-1};
    const int cur = cached.load(std::memory_order_acquire);
    if (cur >= 0) return cur != 0;
    char buf[32] = {};
    const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_AUTO_FAST", buf, static_cast<DWORD>(sizeof buf));
    const bool present = n > 0 && static_cast<size_t>(n) < sizeof buf;
    const bool on = AutoFastPolicyFromEnv(present ? buf : nullptr, present);
    int expected = -1;
    if (cached.compare_exchange_strong(expected, on ? 1 : 0, std::memory_order_acq_rel)) {
        Diag("info", std::string("emu: auto_fast=") + (on ? "1" : "0"));
    }
    return cached.load(std::memory_order_acquire) != 0;
}

// Hito 10 (v0.10.2): MESH_HYBRID_SYNTHETIC_STANDIN=1 reactiva el wrapper
// sintetico EmuStandInPso (opt-in estricto; default OFF, siempre PSO real).
bool SyntheticStandinEnabled() noexcept {
    static const bool enabled = []() noexcept {
        char buf[64] = {};
        const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_SYNTHETIC_STANDIN", buf,
                                                static_cast<DWORD>(sizeof buf));
        if (n == 0 || static_cast<size_t>(n) >= sizeof buf) return false;
        buf[n] = '\0';
        return ParseSyntheticStandin(buf);
    }();
    return enabled;
}

// ---------------------------------------------------------------------------
// Command list ops helpers
// ---------------------------------------------------------------------------
inline void TraceRsEvent(ID3D12GraphicsCommandList* cl, const char* event, bool graphics, const void* rs) {
    if (TraceRootsEnabled()) {
        TraceClRsEvent(reinterpret_cast<uintptr_t>(cl), event, graphics, reinterpret_cast<uintptr_t>(rs));
    }
}

inline bool RootArgsEqual(const track::RootArg& a, const track::RootArg& b) noexcept {
    if (a.kind != b.kind || a.value != b.value) return false;
    if (a.kind == track::RootArg::Consts) return a.consts == b.consts;
    return true;
}

void BindRootArgsImpl(ID3D12GraphicsCommandList* cl, const EmuClOps& ops, const track::BindState& b, bool graphics,
                      const std::vector<int32_t>* map = nullptr,
                      const std::vector<std::pair<uint32_t, uint32_t>>* shrink = nullptr,
                      const std::vector<std::pair<UINT, uint64_t>>* shrinkVas = nullptr,
                      std::vector<track::BoundRootArg>* last = nullptr) {
    for (size_t i = 0; i < b.args.size(); ++i) {
        UINT idx = static_cast<UINT>(i);
        if (map) {
            if (i >= map->size() || (*map)[i] < 0) continue;
            idx = static_cast<UINT>((*map)[i]);
        }
        const track::RootArg& a = b.args[i];
        bool shrunk = false;
        if (graphics && shrink && !shrink->empty()) {
            for (const auto& pr : *shrink) {
                if (pr.first == i) {
                    shrunk = true;
                    break;
                }
            }
        }
        uint64_t shrinkVa = 0ull;
        bool hasShrinkVa = false;
        if (shrunk) {
            if (a.kind == track::RootArg::Consts) {
                if (shrinkVas) {
                    for (const auto& vp : *shrinkVas) {
                        if (vp.first == idx) {
                            shrinkVa = vp.second;
                            hasShrinkVa = true;
                            break;
                        }
                    }
                }
            } else if (a.kind == track::RootArg::Cbv) {
                shrinkVa = a.value;
                hasShrinkVa = true;
            }
        }
        const uint64_t effectiveVa = shrinkVa;
        const bool skip =
            last && i < last->size() && RootArgsEqual((*last)[i].arg, a) && (*last)[i].va == effectiveVa;
        if (!skip) {
            if (TraceRootsEnabled() && a.kind != track::RootArg::None) {
                const char* kind = "none";
                switch (a.kind) {
                case track::RootArg::Table: kind = "table"; break;
                case track::RootArg::Consts: kind = "consts"; break;
                case track::RootArg::Cbv: kind = "cbv"; break;
                case track::RootArg::Srv: kind = "srv"; break;
                case track::RootArg::Uav: kind = "uav"; break;
                default: break;
                }
                char detail[160];
                const int n = std::snprintf(detail, sizeof detail,
                                            "cl=0x%llx graphics=%d root_param=%u kind=%s",
                                            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cl)),
                                            graphics ? 1 : 0, static_cast<unsigned>(idx), kind);
                if (n > 0 && n < static_cast<int>(sizeof detail)) {
                    TraceRootsEvent("bind_root_arg", std::string(detail, static_cast<size_t>(n)));
                }
            }
            if (shrunk) {
                if (hasShrinkVa && ops.setGraphicsRootConstantBufferView) {
                    ops.setGraphicsRootConstantBufferView(cl, idx, shrinkVa);
                }
            } else {
                switch (a.kind) {
                case track::RootArg::Table:
                    if (graphics) {
                        if (ops.setGraphicsRootDescriptorTable)
                            ops.setGraphicsRootDescriptorTable(cl, idx, D3D12_GPU_DESCRIPTOR_HANDLE{a.value});
                    } else {
                        if (ops.setComputeRootDescriptorTable)
                            ops.setComputeRootDescriptorTable(cl, idx, D3D12_GPU_DESCRIPTOR_HANDLE{a.value});
                    }
                    break;
                case track::RootArg::Consts:
                    if (!a.consts.empty() && a.consts.size() <= 64) {
                        if (graphics) {
                            if (ops.setGraphicsRoot32BitConstants)
                                ops.setGraphicsRoot32BitConstants(cl, idx, static_cast<UINT>(a.consts.size()),
                                                                  a.consts.data(), 0);
                        } else {
                            if (ops.setComputeRoot32BitConstants)
                                ops.setComputeRoot32BitConstants(cl, idx, static_cast<UINT>(a.consts.size()),
                                                                 a.consts.data(), 0);
                        }
                    }
                    break;
                case track::RootArg::Cbv:
                    if (graphics) {
                        if (ops.setGraphicsRootConstantBufferView)
                            ops.setGraphicsRootConstantBufferView(cl, idx, a.value);
                    } else {
                        if (ops.setComputeRootConstantBufferView)
                            ops.setComputeRootConstantBufferView(cl, idx, a.value);
                    }
                    break;
                case track::RootArg::Srv:
                    if (graphics) {
                        if (ops.setGraphicsRootShaderResourceView)
                            ops.setGraphicsRootShaderResourceView(cl, idx, a.value);
                    } else {
                        if (ops.setComputeRootShaderResourceView)
                            ops.setComputeRootShaderResourceView(cl, idx, a.value);
                    }
                    break;
                case track::RootArg::Uav:
                    if (graphics) {
                        if (ops.setGraphicsRootUnorderedAccessView)
                            ops.setGraphicsRootUnorderedAccessView(cl, idx, a.value);
                    } else {
                        if (ops.setComputeRootUnorderedAccessView)
                            ops.setComputeRootUnorderedAccessView(cl, idx, a.value);
                    }
                    break;
                default: break;
                }
            }
        }
        if (last) {
            if (last->size() <= i) last->resize(i + 1);
            (*last)[i] = track::BoundRootArg{a, effectiveVa};
        }
    }
}

bool BindComputeOffImpl(ID3D12GraphicsCommandList* cl, const EmuClOps& ops, UINT idx, const UINT off[6],
                        uint64_t offVa, bool offIsCbv) {
    if (idx == 0xFFFFFFFFu || !off) return false;
    if (offIsCbv) {
        if (!ops.setComputeRootConstantBufferView) return false;
        ops.setComputeRootConstantBufferView(cl, idx, offVa);
        return true;
    }
    if (!ops.setComputeRoot32BitConstants) return false;
    ops.setComputeRoot32BitConstants(cl, idx, kEmuOffDwords, off, 0);
    return true;
}

bool BindGraphicsOffImpl(ID3D12GraphicsCommandList* cl, const EmuClOps& ops, UINT idx, const UINT off[6],
                         uint64_t offVa, bool offIsCbv) {
    if (idx == 0xFFFFFFFFu || !off) return false;
    if (offIsCbv) {
        if (!ops.setGraphicsRootConstantBufferView) return false;
        ops.setGraphicsRootConstantBufferView(cl, idx, offVa);
        return true;
    }
    if (!ops.setGraphicsRoot32BitConstants) return false;
    ops.setGraphicsRoot32BitConstants(cl, idx, kEmuOffDwords, off, 0);
    return true;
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

// Restaura en destructor una transicion de estado hecha por el proxy sobre un
// recurso del juego (fail-safe ante excepciones durante la grabacion).
struct ScopedTransitionRestore {
    ID3D12GraphicsCommandList* cl = nullptr;
    const EmuClOps* ops = nullptr;
    ID3D12Resource* res = nullptr;
    D3D12_RESOURCE_STATES from = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES to = D3D12_RESOURCE_STATE_COMMON;
    bool active = false;

    void Arm(ID3D12GraphicsCommandList* c, const EmuClOps* o, ID3D12Resource* r, D3D12_RESOURCE_STATES f,
             D3D12_RESOURCE_STATES t) noexcept {
        cl = c;
        ops = o;
        res = r;
        from = f;
        to = t;
        active = true;
    }
    void RestoreNow() noexcept {
        if (!active || !cl || !ops || !res || !ops->resourceBarrier) {
            active = false;
            return;
        }
        const D3D12_RESOURCE_BARRIER b = MakeTransition(res, from, to);
        ops->resourceBarrier(cl, 1, &b);
        active = false;
    }
    ~ScopedTransitionRestore() { RestoreNow(); }
};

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

}  // namespace

bool TakeScratchAllocDiag(ScratchAllocDiag& out) noexcept { return TakeScratchAllocDiagImpl(out); }
uint64_t DebugScratchClamped() noexcept {
    return g_scratchClampedCount.load(std::memory_order_relaxed);
}
uint64_t DebugScratchAllocFailed() noexcept {
    return g_scratchAllocFailedCount.load(std::memory_order_relaxed);
}
void DebugResetScratchStats() noexcept {
    g_scratchClampedCount.store(0, std::memory_order_relaxed);
    g_scratchAllocFailedCount.store(0, std::memory_order_relaxed);
    g_scratchAllocDiagSet = false;
}
void SetAutoFastOverrideForTest(int value) noexcept {
    if (value < 0) {
        g_autoFastOverride.store(-1, std::memory_order_release);
    } else {
        g_autoFastOverride.store(value != 0 ? 1 : 0, std::memory_order_release);
    }
}
uint64_t DebugMaxObservedInflight() noexcept {
    return g_maxObservedInflight.load(std::memory_order_relaxed);
}
uint64_t DebugInflightWaitCount() noexcept {
    return g_inflightWaitCount.load(std::memory_order_relaxed);
}
void DebugResetInflightStats() noexcept {
    g_maxObservedInflight.store(0, std::memory_order_relaxed);
    g_inflightWaitCount.store(0, std::memory_order_relaxed);
    g_pacingWarnCount.store(0, std::memory_order_relaxed);
}
uint64_t DebugIndirectSkipCount() noexcept {
    return g_indirectSkipCount.load(std::memory_order_relaxed);
}

// Hotfix v0.10.9 (Bloque 1): helpers publicos/testeables de gfx_cbv_shrink.
std::vector<ShrinkConstPayload> PlanShrinkConstPayloads(
    const track::BindState& bs, const std::vector<int32_t>& map,
    const std::vector<std::pair<uint32_t, uint32_t>>& shrink) {
    std::vector<ShrinkConstPayload> out;
    for (const auto& pr : shrink) {
        const uint32_t origIdx = pr.first;
        const uint32_t numDwords = pr.second;
        if (origIdx >= map.size()) continue;
        const int32_t gfxIdx = map[origIdx];
        if (gfxIdx < 0) continue;
        if (origIdx < bs.args.size() && bs.args[origIdx].kind == track::RootArg::Consts &&
            !bs.args[origIdx].consts.empty()) {
            out.push_back(ShrinkConstPayload{static_cast<uint32_t>(gfxIdx), origIdx, numDwords});
        }
    }
    return out;
}

void FillShrinkConstSlot(uint32_t* dst64, const uint32_t* vals, size_t valsCount,
                         uint32_t numDwords) noexcept {
    if (!dst64) return;
    const size_t n = numDwords < 64u ? static_cast<size_t>(numDwords) : 64u;
    for (size_t j = 0; j < n; ++j) {
        dst64[j] = (vals && j < valsCount) ? vals[j] : 0u;
    }
}

#ifdef MESH_HYBRID_TEST_HOOK_API
void BindRootArgsImplForTest(ID3D12GraphicsCommandList* cl, const EmuClOps& ops, const track::BindState& b,
                             bool graphics, const std::vector<int32_t>* map,
                             const std::vector<std::pair<uint32_t, uint32_t>>* shrink,
                             const std::vector<std::pair<UINT, uint64_t>>* shrinkVas) noexcept {
    BindRootArgsImpl(cl, ops, b, graphics, map, shrink, shrinkVas);
}
void BindRootArgsImplTrackedForTest(ID3D12GraphicsCommandList* cl, const EmuClOps& ops, const track::BindState& b,
                                    bool graphics, const std::vector<int32_t>* map,
                                    const std::vector<std::pair<uint32_t, uint32_t>>* shrink,
                                    const std::vector<std::pair<UINT, uint64_t>>* shrinkVas,
                                    std::vector<track::BoundRootArg>* last) noexcept {
    BindRootArgsImpl(cl, ops, b, graphics, map, shrink, shrinkVas, last);
}
void* RegisterDummyEmuPsoForTest(void* key, uint64_t layoutHash) noexcept {
    try {
        if (!key) return nullptr;
        auto sp = std::make_shared<EmuPso>();
        sp->layoutHash = layoutHash;
        sp->rejected = true;
        if (!RegisterPsoPointer(key, sp)) return nullptr;
        RetainEmuPso(sp);
        return sp.get();
    } catch (...) {
        return nullptr;
    }
}
void UnregisterEmuPsoForTest(void* key) noexcept { UnregisterEmuPso(key); }
void* ResolveCachedEmuPsoForTest(void* cl) noexcept {
    try {
        auto s = track::FindClState(cl);
        if (!s) return nullptr;
        return GetCachedEmuPsoForCl(*s);
    } catch (...) {
        return nullptr;
    }
}
#endif

// Hito 10 (v0.10.2): descomposicion del stream mesh en base/emu/pod con
// paridad exacta con Rust `engine.rs` (mismas exclusiones y preservacion raw
// de todos los subobjetos, incluido FLAGS/DS2/RASTERIZER1/2/VIEW_INSTANCING).
bool SplitMeshPipelineStream(const StreamView& sv, MeshStreamParts& out) noexcept {
    out = MeshStreamParts{};
    if (!sv.ok) return false;
    try {
        out.baseStream.reserve(sv.total);
        out.emuBaseStream.reserve(sv.total);
        out.podBaseStream.reserve(sv.total);
        for (const StreamItem& it : sv.items) {
            if (!it.ptr) continue;
            switch (it.type) {
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
                AppendRaw(out.baseStream, it.ptr, it.size);
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: {
                AppendRaw(out.baseStream, it.ptr, it.size);
                uint32_t f = 0;
                if (it.size >= 8) std::memcpy(&f, it.ptr + 4, sizeof f);
                AppendSubobj(out.emuBaseStream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS,
                             mh::SanitizeGfxPipelineFlags(f));
                if (mh::pso_cache::IsSafePodGfxSubobject(static_cast<uint32_t>(it.type))) {
                    AppendRaw(out.podBaseStream, it.ptr, it.size);
                } else {
                    out.podGfxStreamSafe = false;
                }
                break;
            }
            default:
                AppendRaw(out.baseStream, it.ptr, it.size);
                AppendRaw(out.emuBaseStream, it.ptr, it.size);
                if (mh::pso_cache::IsSafePodGfxSubobject(static_cast<uint32_t>(it.type))) {
                    AppendRaw(out.podBaseStream, it.ptr, it.size);
                } else {
                    out.podGfxStreamSafe = false;
                }
                break;
            }
        }
        if (out.podBaseStream.empty() || (out.podBaseStream.size() & 7u) != 0u) out.podGfxStreamSafe = false;
        // Converted graphics PSO: empty INPUT_LAYOUT canonico antes de que el
        // llamador anada ROOT_SIGNATURE (variante gfx) y PS/VS/topologia.
        mh::AppendEmptyInputLayout(out.emuBaseStream);
        return true;
    } catch (...) {
        out = MeshStreamParts{};
        return false;
    }
}

namespace {

// ---------------------------------------------------------------------------
// Native 18 lowering del PS (si el dispositivo no soporta ops nativas 16-bit)
// ---------------------------------------------------------------------------
void LowerPsIfNeeded(ID3D12Device* dev, const D3D12_SHADER_BYTECODE* ps, std::vector<uint8_t>& outUsed,
                     bool& lowered, bool& failed) {
    lowered = false;
    failed = false;
    outUsed.clear();
    if (!ps || !ps->pShaderBytecode || !ps->BytecodeLength) return;
    const uint8_t* p = static_cast<const uint8_t*>(ps->pShaderBytecode);
    outUsed.assign(p, p + ps->BytecodeLength);
    if (!ShaderNeedsNative16(p, ps->BytecodeLength)) return;
    if (GetDeviceNative16(dev)) return;
#ifdef MESH_HYBRID_WITH_DXIL
    const size_t origBytes = outUsed.size();
    int32_t hr = 0;
    std::string err;
    const std::vector<uint8_t> low = mh::dxil::Lower16Bytecode(outUsed, &hr, &err);
    if (!low.empty() && SUCCEEDED(static_cast<HRESULT>(hr))) {
        outUsed = low;
        lowered = true;
        Diag("info", "emu: PS lower16 aplicado bytes=" + std::to_string(origBytes) + " -> " +
                         std::to_string(outUsed.size()));
    } else {
        failed = true;
        char hrb[24];
        std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
        const std::string why = err.empty() ? std::string("desconocido") : err;
        Diag("warn", std::string("emu: Lower16Bytecode(PS) fallo hr=") + hrb + " bytes=" +
                         std::to_string(origBytes) + " motivo=" + why +
                         " (Native16=0; se omite el PSO gfx emulado y se degrada al fallback real del stream)");
    }
#else
    (void)dev;
    failed = true;
#endif
}

// ---------------------------------------------------------------------------
// Registro de comandos / signatures mesh
// ---------------------------------------------------------------------------
struct MeshSigInfo {
    CommandSignatureLayout layout;
    const void* rootSig = nullptr;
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

// Hito 6.1: telemetria opt-in de perfilado de CreatePipelineState
// (MESH_HYBRID_PROFILE_PSO=1). Coste cero cuando esta desactivada.
bool ProfilePsoEnabled() noexcept {
    static std::atomic<int> state{-1};
    int cur = state.load(std::memory_order_acquire);
    if (cur >= 0) return cur != 0;
    wchar_t v[16];
    const DWORD n = GetEnvironmentVariableW(L"MESH_HYBRID_PROFILE_PSO", v, 15);
    const bool on = (n > 0 && n < 15 && !(v[0] == L'0' && v[1] == L'\0'));
    state.store(on ? 1 : 0, std::memory_order_release);
    return on;
}

double QpcNowMs() noexcept {
    static double invFreqMs = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? (1000.0 / static_cast<double>(f.QuadPart)) : 0.0;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * invFreqMs;
}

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

std::wstring ResolvePipelineLibPath(const std::wstring& psoCachePath) {
    wchar_t buf[2048];
    const DWORD n = GetEnvironmentVariableW(L"MESH_HYBRID_PIPELINE_LIB", buf, 2048);
    if (n > 0 && n < 2048) return std::wstring(buf, n);
    if (!psoCachePath.empty()) {
        std::wstring parent = psoCachePath;
        const size_t slash = parent.find_last_of(L"\\/");
        if (slash != std::wstring::npos) return parent.substr(0, slash + 1) + L"pipeline_lib.bin";
    }
    std::wstring cacheRoot;
    {
        std::lock_guard<std::mutex> lk(g_pathMu);
        cacheRoot = g_cacheRoot;
    }
    if (cacheRoot.empty()) return L"pipeline_lib.bin";
    return mh::pipeline_lib::DefaultPipelineLibPath(cacheRoot);
}

bool MetaIndexEnabled() noexcept {
    static const bool enabled = []() noexcept {
        wchar_t v[64]{};
        const DWORD n = GetEnvironmentVariableW(L"MESH_HYBRID_META_INDEX", v, 63);
        if (n == 0 || n >= 63) return true;
        v[n] = L'\0';
        return !(_wcsicmp(v, L"0") == 0 || _wcsicmp(v, L"false") == 0 || _wcsicmp(v, L"off") == 0);
    }();
    return enabled;
}

std::wstring ResolveMetaIndexPath(const std::wstring& pipeLibPath) {
    wchar_t buf[2048];
    const DWORD n = GetEnvironmentVariableW(L"MESH_HYBRID_META_INDEX_PATH", buf, 2048);
    if (n > 0 && n < 2048) return std::wstring(buf, n);
    return mh::meta_index::DefaultMetaIndexPath(pipeLibPath);
}

namespace {
std::atomic<int> g_barrierFusionOverride{-1};
}

bool BarrierFusionEnabled() noexcept {
    const int ov = g_barrierFusionOverride.load(std::memory_order_acquire);
    if (ov == 1) return true;
    if (ov == 0) return false;
    static const bool enabled = []() noexcept {
        char v[64]{};
        const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_BARRIER_FUSION", v, 63);
        if (n == 0) return BarrierFusionEnabledFromEnv(nullptr, false);
        if (n >= 63) return true;
        v[n] = '\0';
        return BarrierFusionEnabledFromEnv(v, true);
    }();
    return enabled;
}

bool PackedAttrEnabled() noexcept {
    static const bool enabled = []() noexcept {
        char v[64]{};
        const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_PACKED_ATTR", v, 63);
        if (n == 0) return PackedAttrEnabledFromEnv(nullptr);
        if (n >= 63) return true;
        v[n] = '\0';
        return PackedAttrEnabledFromEnv(v);
    }();
    return enabled;
}

Tier0Mode Tier0ModeCached() noexcept {
    static const Tier0Mode mode = []() noexcept {
        char v[64]{};
        const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_TIER0", v, 63);
        if (n == 0) return Tier0ModeFromEnv(nullptr);
        if (n >= 63) return Tier0Mode::kAuto;
        v[n] = '\0';
        return Tier0ModeFromEnv(v);
    }();
    return mode;
}

bool Tier0Enabled() noexcept {
    return Tier0ModeCached() == Tier0Mode::kForce;
}

struct CsPsoCacheKey {
    uintptr_t computeRs = 0;
    uint32_t csCrc32 = 0;
    uint32_t csLen = 0;
    bool operator==(const CsPsoCacheKey& o) const noexcept {
        return computeRs == o.computeRs && csCrc32 == o.csCrc32 && csLen == o.csLen;
    }
};

struct CsPsoCacheKeyHash {
    size_t operator()(const CsPsoCacheKey& k) const noexcept {
        return static_cast<size_t>(registry::Mix64(
            static_cast<uint64_t>(k.computeRs) ^
            (static_cast<uint64_t>(k.csCrc32) << 32) ^
            static_cast<uint64_t>(k.csLen)));
    }
};

uint64_t HashStandInKey(const void* baseStream, size_t len) noexcept {
    constexpr uint64_t kOffset = 0xCBF29CE484222325ull;
    constexpr uint64_t kPrime = 0x00000100000001B3ull;
    uint64_t h = kOffset;
    const uint8_t* p = static_cast<const uint8_t*>(baseStream);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= kPrime;
    }
    return registry::Mix64(h);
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
    case mh::pso_cache::PsoStage::AsCs: return "as_cs";
    case mh::pso_cache::PsoStage::GfxTier0: return "gfx_tier0";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// Hotfix v0.10.4 (Bloque 2/3): diagnostico de fallos de driver en PSOs.
// Registra stage/source/hr/removed_reason (siempre que haya device) para
// distinguir DEVICE_REMOVED de rechazos recuperables (E_INVALIDARG, etc.).
// ---------------------------------------------------------------------------
const char* HrSymbolicName(HRESULT hr) noexcept {
    switch (static_cast<uint32_t>(hr)) {
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_REMOVED): return "DXGI_ERROR_DEVICE_REMOVED";
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_HUNG): return "DXGI_ERROR_DEVICE_HUNG";
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_RESET): return "DXGI_ERROR_DEVICE_RESET";
    case static_cast<uint32_t>(DXGI_ERROR_DRIVER_INTERNAL_ERROR): return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case static_cast<uint32_t>(DXGI_ERROR_INVALID_CALL): return "DXGI_ERROR_INVALID_CALL";
    case static_cast<uint32_t>(DXGI_ERROR_UNSUPPORTED): return "DXGI_ERROR_UNSUPPORTED";
    case static_cast<uint32_t>(DXGI_ERROR_NOT_FOUND): return "DXGI_ERROR_NOT_FOUND";
    case static_cast<uint32_t>(E_INVALIDARG): return "E_INVALIDARG";
    case static_cast<uint32_t>(E_OUTOFMEMORY): return "E_OUTOFMEMORY";
    case static_cast<uint32_t>(E_NOINTERFACE): return "E_NOINTERFACE";
    case static_cast<uint32_t>(E_FAIL): return "E_FAIL";
    case static_cast<uint32_t>(D3D12_ERROR_ADAPTER_NOT_FOUND): return "D3D12_ERROR_ADAPTER_NOT_FOUND";
    case static_cast<uint32_t>(D3D12_ERROR_DRIVER_VERSION_MISMATCH): return "D3D12_ERROR_DRIVER_VERSION_MISMATCH";
    default: return "UNKNOWN";
    }
}

const char* RemovedReasonName(HRESULT r) noexcept {
    if (r == S_OK) return "S_OK";
    switch (static_cast<uint32_t>(r)) {
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_HUNG): return "DXGI_ERROR_DEVICE_HUNG";
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_REMOVED): return "DXGI_ERROR_DEVICE_REMOVED";
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_RESET): return "DXGI_ERROR_DEVICE_RESET";
    case static_cast<uint32_t>(DXGI_ERROR_DRIVER_INTERNAL_ERROR): return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case static_cast<uint32_t>(DXGI_ERROR_INVALID_CALL): return "DXGI_ERROR_INVALID_CALL";
    case static_cast<uint32_t>(E_OUTOFMEMORY): return "E_OUTOFMEMORY";
    case static_cast<uint32_t>(E_INVALIDARG): return "E_INVALIDARG";
    default: return "UNKNOWN";
    }
}

// Campo " removed_reason=..." (o 0x... (NOMBRE) si fallo). `removed` indica
// si el device quedo removido (GetDeviceRemovedReason fallo).
std::string RemovedReasonField(ID3D12Device* dev, bool& removed) noexcept {
    removed = false;
    if (!dev) return " removed_reason=unavailable";
    HRESULT rr = S_OK;
    try {
        rr = dev->GetDeviceRemovedReason();
    } catch (...) {
        return " removed_reason=unavailable";
    }
    if (SUCCEEDED(rr)) return " removed_reason=none";
    removed = true;
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(rr)));
    return std::string(" removed_reason=") + buf + " (" + RemovedReasonName(rr) + ")";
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

struct PsoFailureKey {
    uint64_t layoutHash = 0;
    uint64_t auxHash = 0;
    uint32_t stage = 0;
    bool operator==(const PsoFailureKey& o) const noexcept {
        return layoutHash == o.layoutHash && auxHash == o.auxHash && stage == o.stage;
    }
};

struct PsoFailureKeyHash {
    size_t operator()(const PsoFailureKey& k) const noexcept {
        uint64_t h = registry::Mix64(k.layoutHash ^ (static_cast<uint64_t>(k.stage) * 0x9E3779B97F4A7C15ull));
        h = registry::Mix64(h ^ k.auxHash);
        return static_cast<size_t>(h);
    }
};

struct PsoCacheDeviceState {
    std::mutex mu;
    bool tried = false;
    bool enabled = false;
    std::wstring path;
    std::wstring pipeLibPath;
    uint64_t adapterLuid = 0;
    uint64_t driverVersion = 0;
    std::vector<mh::pso_cache::PsoCacheEntry> entries;
    std::unordered_map<PsoCacheKey, const std::vector<uint8_t>*, PsoCacheKeyHash> blobs;
    // Hotfix v0.10.8 (Bloque 3): cache negativa de fallos deterministas
    // E_INVALIDARG de variantes PSO por device, clave (layout, stage, aux).
    // failedDetailLogged deduplica driver_pso_failure_detail una vez por clave.
    std::unordered_set<PsoFailureKey, PsoFailureKeyHash> failedVariants;
    std::unordered_set<PsoFailureKey, PsoFailureKeyHash> failedDetailLogged;
    // Hito 7 Fase 2: ID3D12PipelineLibrary1 cargada desde cache/pipeline_lib.bin
    // (camino rapido estilo SCSKiller; fallback automatico a pso_cache.bin v2).
    // Hotfix v0.10.4 (Issue #2 cold-start NVIDIA): ID3D12Device1::
    // CreatePipelineLibrary NO copia el blob de entrada; el puntero debe seguir
    // valido durante TODA la vida de pipeLib. Se retiene aqui el buffer del
    // fichero (vector contiguo, alineado 16 B por operator new x64) sin moverlo
    // ni modificarlo tras crear la libreria. Declarado antes de `pipeLib` para
    // que se destruya despues de liberar la libreria.
    std::vector<uint8_t> pipeLibBlob;
    ComPtr<ID3D12PipelineLibrary1> pipeLib;
    uint32_t pipeLibEntries = 0;
    // Hito 8A: indice Zero-Parse O(1) (meta_index.bin, MHMI v1) + dedup CS PSO
    // + stand-in PSO global unico (solo si el juego llama GetCachedBlob).
    std::shared_ptr<mh::meta_index::MetaIndexTable> metaIndex;
    std::unordered_map<CsPsoCacheKey, ComPtr<ID3D12PipelineState>, CsPsoCacheKeyHash> csPsoCache;
    ComPtr<ID3D12PipelineState> globalStandInPso;
    // Hito 7 Fase 2: cache en RAM de blobs CachedPSO para PSOs stand-in (no se
    // comparte el puntero ID3D12PipelineState* entre EmuPso distintos).
    std::unordered_map<uint64_t, std::vector<uint8_t>> standInBlobs;
    // Hito 7 Fase 2: deduplicacion de root signatures auxiliares por originalHash64.
    std::unordered_map<uint64_t, std::pair<ComPtr<ID3D12RootSignature>, ComPtr<ID3D12RootSignature>>> rsCache;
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
    st.pipeLibPath = ResolvePipelineLibPath(st.path);
    const std::string pathUtf8 = PsoCachePathUtf8(st.path);
    const std::string pipeLibUtf8 = PsoCachePathUtf8(st.pipeLibPath);
    const bool prof = ProfilePsoEnabled();
    const double t0 = prof ? QpcNowMs() : 0.0;
    uint64_t luid = 0;
    uint64_t dv = 0;
    std::string ierr;
    if (!mh::pso_cache::QueryPsoCacheIdentity(dev, luid, dv, &ierr)) {
        Diag("info", "emu: pso_cache deshabilitado (identidad adapter/driver no disponible" +
                         (ierr.empty() ? std::string() : ": " + ierr) + ")");
        return;
    }
    const double tId = prof ? QpcNowMs() : 0.0;
    st.adapterLuid = luid;
    st.driverVersion = dv;

    // Hito 7 Fase 2: intentar cargar cache/pipeline_lib.bin (ID3D12PipelineLibrary1)
    // antes de pso_cache.bin v2. Cualquier fallo es limpio y no bloquea v2.
    {
        uint32_t plEntries = 0;
        std::vector<uint8_t> plBlob;
        std::string plErr;
        if (mh::pipeline_lib::LoadPipelineLibrary(st.pipeLibPath, luid, dv, registry::kConvertAbiCurrent,
                                                  plEntries, plBlob, &plErr)) {
            ID3D12Device1* dev1 = nullptr;
            if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev1))) && dev1) {
                // Hotfix v0.10.4: retener el blob en el estado del device durante
                // toda la vida de la pipeline library (el runtime NO copia el
                // puntero; leer memoria liberada provocaba DEVICE_REMOVED en
                // NVIDIA al primer LoadComputePipeline/LoadPipeline). Vector
                // contiguo alineado 16 B (operator new x64); nunca se modifica
                // ni se mueve tras CreatePipelineLibrary.
                st.pipeLibBlob = std::move(plBlob);
                ID3D12PipelineLibrary1* lib1 = nullptr;
                const HRESULT lhr =
                    dev1->CreatePipelineLibrary(st.pipeLibBlob.data(), st.pipeLibBlob.size(), IID_PPV_ARGS(&lib1));
                dev1->Release();
                if (SUCCEEDED(lhr) && lib1) {
                    st.pipeLib.Attach(lib1);
                    st.pipeLibEntries = plEntries;
                    Diag("info", "emu: pipeline_lib cargado path=" + pipeLibUtf8 +
                                     " entries=" + std::to_string(plEntries) +
                                     " bytes=" + std::to_string(st.pipeLibBlob.size()));
                    if (MetaIndexEnabled()) {
                        const std::wstring miPath = ResolveMetaIndexPath(st.pipeLibPath);
                        auto tbl = std::make_shared<mh::meta_index::MetaIndexTable>();
                        std::string miErr;
                        if (mh::meta_index::MetaIndexTable::LoadFile(
                                miPath, luid, dv, registry::kConvertAbiCurrent, *tbl, &miErr)) {
                            const size_t ec = tbl->EntryCount();
                            const size_t bc = tbl->BlobCount();
                            st.metaIndex = std::move(tbl);
                            Diag("info", "emu: meta_index cargado entries=" + std::to_string(ec) +
                                             " blobs=" + std::to_string(bc));
                        } else if (miErr != "open failed") {
                            Diag("warn", "emu: meta_index ignorado reason=" + miErr);
                        }
                    }
                } else {
                    if (lib1) lib1->Release();
                    // Limpiar el blob retenido si la libreria no se creo.
                    std::vector<uint8_t>().swap(st.pipeLibBlob);
                    LogDriverPsoFailure("create_pipeline_library", "pipeline_lib", lhr, dev, std::string());
                    if (IsDeviceRemovedHr(dev, lhr)) {
                        Diag("warn", "emu: device removed durante CreatePipelineLibrary; pso_cache no se usa");
                        return;
                    }
                    // Errores recuperables (E_INVALIDARG, adapter/driver mismatch):
                    // degradar limpiamente a pso_cache.bin v2 sin reintentar.
                    Diag("info", "emu: pipeline_lib rechazado por driver; fallback a pso_cache.bin v2");
                }
            }
        } else if (plErr != "open failed") {
            Diag("info", "emu: pipeline_lib ignorado path=" + pipeLibUtf8 + " err=" + plErr);
        }
    }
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
    const double tLoad = prof ? QpcNowMs() : 0.0;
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
    if (prof) {
        const double tEnd = QpcNowMs();
        char pb[192];
        std::snprintf(pb, sizeof pb, "emu: profile_pso_cache_init identity_ms=%.3f load_ms=%.3f index_ms=%.3f total_ms=%.3f entries=%zu",
                      tId - t0, tLoad - tId, tEnd - tLoad, tEnd - t0, st.entries.size());
        Diag("info", pb);
        std::fprintf(stderr, "[profile] %s\n", pb);
    }
}

ID3D12PipelineLibrary1* GetPipelineLibrary(ID3D12Device* dev) noexcept {
    try {
        if (!dev) return nullptr;
        PsoCacheDeviceState* st = GetPsoCacheDeviceState(dev);
        if (!st) return nullptr;
        std::lock_guard<std::mutex> lk(st->mu);
        if (!st->tried) InitPsoCacheLocked(dev, *st);
        return st->pipeLib.Get();
    } catch (...) {
        return nullptr;
    }
}

// Hito 8A: wrapper COM ligero sin llamada al driver por PSO de juego.
// Reemplaza la creacion real de un stand-in PSO en ID3D12Device2::CreatePipelineState
// manteniendo identidad unica de puntero, refcount atomico y GetCachedBlob perezoso.
class EmuStandInPso final : public ID3D12PipelineState {
public:
    using FnCreateGfxPso = HRESULT (*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);

    EmuStandInPso(ID3D12Device* dev, ID3D12RootSignature* gfxRs, FnCreateGfxPso createGfx, bool isLine) noexcept
        : dev_(dev), gfxRs_(gfxRs), createGfx_(createGfx), isLine_(isLine) {
        if (dev_) dev_->AddRef();
        if (gfxRs_) gfxRs_->AddRef();
    }

    ~EmuStandInPso() {
        if (gfxRs_) gfxRs_->Release();
        if (dev_) dev_->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (IsSupportedPsoRiid(riid)) {
            AddRef();
            *ppvObject = static_cast<ID3D12PipelineState*>(this);
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG prev = refCount_.fetch_sub(1u, std::memory_order_acq_rel);
        if (prev == 1u) {
            std::atomic_thread_fence(std::memory_order_acquire);
            UnregisterEmuPso(static_cast<void*>(this));
            delete this;
            return 0u;
        }
        return prev - 1u;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT* pDataSize, void*) override {
        if (pDataSize) *pDataSize = 0u;
        return DXGI_ERROR_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppvDevice) override {
        if (!ppvDevice) return E_POINTER;
        *ppvDevice = nullptr;
        if (!dev_) return E_FAIL;
        return dev_->QueryInterface(riid, ppvDevice);
    }

    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** ppBlob) override {
        if (!ppBlob) return E_POINTER;
        *ppBlob = nullptr;
#ifdef MESH_HYBRID_WITH_DXIL
        if (!dev_ || !gfxRs_ || !createGfx_) return E_FAIL;
        PsoCacheDeviceState* pst = GetPsoCacheDeviceState(dev_);
        if (!pst) return E_FAIL;
        std::lock_guard<std::mutex> lk(pst->mu);
        if (!pst->globalStandInPso) {
            const std::vector<uint8_t> nullVs = mh::dxil::NullVsBytecode();
            if (nullVs.empty()) return E_FAIL;
            std::vector<char> buf;
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, gfxRs_);
            D3D12_SHADER_BYTECODE vs{};
            vs.pShaderBytecode = nullVs.data();
            vs.BytecodeLength = nullVs.size();
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vs);
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                         isLine_ ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
            const D3D12_PIPELINE_STATE_STREAM_DESC sd = MakeStreamDesc(buf, buf.size());
            ID3D12PipelineState* rawPso = nullptr;
            const HRESULT hr = createGfx_(static_cast<ID3D12Device2*>(dev_), &sd, IID_PPV_ARGS(&rawPso));
            if (FAILED(hr) || !rawPso) {
                if (rawPso) rawPso->Release();
                return FAILED(hr) ? hr : E_FAIL;
            }
            pst->globalStandInPso.Attach(rawPso);
        }
        return pst->globalStandInPso->GetCachedBlob(ppBlob);
#else
        return E_FAIL;
#endif
    }

private:
    std::atomic<ULONG> refCount_{1u};
    ID3D12Device* dev_ = nullptr;
    ID3D12RootSignature* gfxRs_ = nullptr;
    FnCreateGfxPso createGfx_ = nullptr;
    bool isLine_ = false;
};

bool ReadBinaryFileOpt(const std::wstring& path, std::vector<uint8_t>& out) noexcept {
    out.clear();
    try {
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        if (!in) return false;
        in.seekg(0, std::ios::end);
        const std::streamoff endPos = in.tellg();
        if (endPos <= 0 || !in || endPos > (64ll << 20)) return false;
        in.seekg(0, std::ios::beg);
        out.resize(static_cast<size_t>(endPos));
        if (!in.read(reinterpret_cast<char*>(out.data()), endPos)) {
            out.clear();
            return false;
        }
        return true;
    } catch (...) {
        out.clear();
        return false;
    }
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
    if (IsPsoVariantFailed(dev, layoutHash, static_cast<uint32_t>(stage), auxHash)) {
        hr = E_INVALIDARG;
        return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = rs;
    cd.CS.pShaderBytecode = cs.data();
    cd.CS.BytecodeLength = cs.size();
    // Hito 7 Fase 2: intentar ID3D12PipelineLibrary1 primero (O(1) driver cache).
    if (bundleCrc32 != 0u) {
        if (ID3D12PipelineLibrary1* lib = GetPipelineLibrary(dev)) {
            const std::wstring key = mh::pipeline_lib::MakePipelineKey(
                layoutHash, static_cast<uint32_t>(stage), bundleCrc32, auxHash);
            ID3D12PipelineState* psoLib = nullptr;
            const HRESULT lhr = lib->LoadComputePipeline(key.c_str(), &cd, IID_PPV_ARGS(&psoLib));
            if (SUCCEEDED(lhr) && psoLib) {
                Diag("info", "emu: pipeline_lib hit stage=" + std::string(PsoStageName(stage)) +
                                 " layout=" + Hex64(layoutHash));
                hr = lhr;
                return psoLib;
            }
            if (psoLib) psoLib->Release();
            const HRESULT effLhr = FAILED(lhr) ? lhr : E_FAIL;
            LogDriverPsoFailure(PsoStageName(stage), "pipeline_lib", effLhr, dev, Hex64(layoutHash));
            if (IsDeviceRemovedHr(dev, effLhr)) {
                hr = effLhr;
                return nullptr;
            }
        }
    }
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
        const HRESULT effHr = FAILED(hr) ? hr : E_FAIL;
        hr = effHr;
        char hrb[24];
        std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(effHr));
        bool removed = false;
        const std::string rrField = RemovedReasonField(dev, removed);
        const std::string reasonSuffix = removed ? std::string() : std::string("; reintento sin CachedPSO");
        Diag("warn", "emu: pso_cache rechazado stage=" + std::string(PsoStageName(stage)) + " hr=" + hrb + " (" +
                         HrSymbolicName(effHr) + ")" + rrField + reasonSuffix);
        if (IsDeviceRemovedHr(dev, effHr)) return nullptr;
        cd.CachedPSO = D3D12_CACHED_PIPELINE_STATE {};
    }
    ID3D12PipelineState* pso = nullptr;
    hr = ops.createComputePso(dev, &cd, IID_PPV_ARGS(&pso));
    if (FAILED(hr) || !pso) {
        if (pso) pso->Release();
        hr = FAILED(hr) ? hr : E_FAIL;
        LogDriverPsoFailure(PsoStageName(stage), "live", hr, dev, Hex64(layoutHash));
        if (IsCacheablePsoFailureHr(static_cast<int32_t>(hr))) {
            MarkPsoVariantFailed(dev, layoutHash, static_cast<uint32_t>(stage), auxHash);
        }
        return nullptr;
    }
    return pso;
}

// Hito 6.1: escribe <bundleDir>\gfx_state.bin de forma atomica si aun no existe.
// Solo contiene subobjetos POD sin punteros verificados con IsSafePodGfxSubobject.
void WriteGfxStateSidecarIfMissing(const std::wstring& bundleDir, const std::vector<char>& podState) noexcept {
    if (bundleDir.empty() || podState.empty() || (podState.size() & 7u) != 0u) return;
    try {
        std::wstring dst = bundleDir;
        if (dst.back() != L'\\' && dst.back() != L'/') dst.push_back(L'\\');
        dst += L"gfx_state.bin";
        if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) return;
        const std::wstring tmp = dst + L".tmp." + std::to_wstring(GetCurrentProcessId());
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        const BOOL ok = WriteFile(h, podState.data(), static_cast<DWORD>(podState.size()), &written, nullptr) &&
                        written == static_cast<DWORD>(podState.size());
        CloseHandle(h);
        if (!ok) {
            DeleteFileW(tmp.c_str());
            return;
        }
        if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmp.c_str());
        }
    } catch (...) {
    }
}

bool CachedBundleExists(const std::wstring& cacheRoot, uint64_t layoutHash) noexcept {
    if (cacheRoot.empty() || layoutHash == 0) return false;
    try {
        for (const bool packed : {true, false}) {
            std::wstring p = mh::dxil::BundleDirWithParity(cacheRoot, layoutHash, packed);
            if (!p.empty()) p += L"\\meta.bin";
            const DWORD attr = GetFileAttributesW(p.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

ID3D12PipelineState* CreateGfxPso(ID3D12Device2* dev, const std::vector<char>& baseStream,
                                  const std::vector<uint8_t>& psBytes, const std::vector<uint8_t>& vsBytes,
                                  HRESULT& hr, const EmuDeviceOps& ops, uint64_t layoutHash = 0,
                                  uint32_t bundleCrc32 = 0,
                                  mh::pso_cache::PsoStage stage = mh::pso_cache::PsoStage::GfxFast,
                                  uint64_t auxHash = 0, bool useCache = false, bool isLine = false,
                                  uint32_t origRsFlags = 0, uint32_t gfxRsFlags = 0) {
    if (!dev || !ops.createGfxPso || vsBytes.empty()) {
        hr = E_INVALIDARG;
        return nullptr;
    }
    if (IsPsoVariantFailed(dev, layoutHash, static_cast<uint32_t>(stage), auxHash)) {
        hr = E_INVALIDARG;
        return nullptr;
    }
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
                 isLine ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    // Hito 6.1: consumir blob CachedPSO para GfxFast/GfxFallback cuando el stream
    // base es 100% POD y coincide aux_hash con el sidecar gfx_state.bin usado por
    // mesh_warmer.exe. Fail-safe: si el driver rechaza el blob, reintentar sin el.
    if (useCache && bundleCrc32 != 0u) {
        // Hito 7 Fase 2: intentar ID3D12PipelineLibrary1 primero.
        if (ID3D12PipelineLibrary1* lib = GetPipelineLibrary(dev)) {
            const std::wstring key = mh::pipeline_lib::MakePipelineKey(
                layoutHash, static_cast<uint32_t>(stage), bundleCrc32, auxHash);
            const D3D12_PIPELINE_STATE_STREAM_DESC ld = MakeStreamDesc(buf, buf.size());
            ID3D12PipelineState* psoLib = nullptr;
            const HRESULT lhr = lib->LoadPipeline(key.c_str(), &ld, IID_PPV_ARGS(&psoLib));
            if (SUCCEEDED(lhr) && psoLib) {
                Diag("info", "emu: pipeline_lib hit stage=" + std::string(PsoStageName(stage)) +
                                 " layout=" + Hex64(layoutHash));
                hr = lhr;
                return psoLib;
            }
            if (psoLib) psoLib->Release();
            const HRESULT effLhr = FAILED(lhr) ? lhr : E_FAIL;
            LogDriverPsoFailure(PsoStageName(stage), "pipeline_lib", effLhr, dev, Hex64(layoutHash));
            LogDriverPsoFailureDetail(PsoStageName(stage), layoutHash, buf, psBytes.size(), origRsFlags, gfxRsFlags,
                                      dev, auxHash);
            if (IsDeviceRemovedHr(dev, effLhr)) {
                hr = effLhr;
                return nullptr;
            }
        }
        const std::vector<uint8_t>* cached = LookupCachedPso(dev, layoutHash, bundleCrc32, stage, auxHash);
        if (!cached) {
            if (g_psoCacheMissLog.Allow(64)) {
                Diag("info", "emu: pso_cache miss stage=" + std::string(PsoStageName(stage)) +
                                 " layout=" + Hex64(layoutHash));
            }
        } else {
            std::vector<char> cachedBuf = buf;
            D3D12_CACHED_PIPELINE_STATE cps{};
            cps.pCachedBlob = cached->data();
            cps.CachedBlobSizeInBytes = cached->size();
            AppendSubobj(cachedBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, cps);
            const D3D12_PIPELINE_STATE_STREAM_DESC cd = MakeStreamDesc(cachedBuf, cachedBuf.size());
            ID3D12PipelineState* psoCached = nullptr;
            hr = ops.createGfxPso(dev, &cd, IID_PPV_ARGS(&psoCached));
            if (SUCCEEDED(hr) && psoCached) {
                Diag("info", "emu: pso_cache hit stage=" + std::string(PsoStageName(stage)) +
                                 " layout=" + Hex64(layoutHash) + " bytes=" + std::to_string(cached->size()));
                return psoCached;
            }
            if (psoCached) psoCached->Release();
            const HRESULT effHr = FAILED(hr) ? hr : E_FAIL;
            hr = effHr;
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(effHr));
            bool removed = false;
            const std::string rrField = RemovedReasonField(dev, removed);
            const std::string reasonSuffix = removed ? std::string() : std::string("; reintento sin CachedPSO");
            Diag("warn", "emu: pso_cache rechazado stage=" + std::string(PsoStageName(stage)) + " hr=" + hrb +
                             " (" + HrSymbolicName(effHr) + ")" + rrField + reasonSuffix);
            LogDriverPsoFailureDetail(PsoStageName(stage), layoutHash, cachedBuf, psBytes.size(), origRsFlags,
                                      gfxRsFlags, dev, auxHash);
            if (IsDeviceRemovedHr(dev, effHr)) return nullptr;
        }
    }
    const D3D12_PIPELINE_STATE_STREAM_DESC d = MakeStreamDesc(buf, buf.size());
    ID3D12PipelineState* pso = nullptr;
    hr = ops.createGfxPso(dev, &d, IID_PPV_ARGS(&pso));
    if (FAILED(hr) || !pso) {
        if (pso) pso->Release();
        hr = FAILED(hr) ? hr : E_FAIL;
        LogDriverPsoFailure(PsoStageName(stage), "live", hr, dev, Hex64(layoutHash));
        LogDriverPsoFailureDetail(PsoStageName(stage), layoutHash, buf, psBytes.size(), origRsFlags, gfxRsFlags,
                                  dev, auxHash);
        if (IsCacheablePsoFailureHr(static_cast<int32_t>(hr))) {
            MarkPsoVariantFailed(dev, layoutHash, static_cast<uint32_t>(stage), auxHash);
        }
        return nullptr;
    }
    return pso;
}
#endif  // MESH_HYBRID_WITH_DXIL

#ifdef MESH_HYBRID_WITH_DXIL
// ---------------------------------------------------------------------------
// Hito 10 (v0.10.2, paridad Rust): seleccion del PSO visible para el juego.
// Por defecto SIEMPRE un ID3D12PipelineState* real del driver (variante
// existente, dummy compute PSO o fallback null_vs del stream). El wrapper
// sintetico EmuStandInPso queda opt-in via MESH_HYBRID_SYNTHETIC_STANDIN=1.
// ---------------------------------------------------------------------------
void* ComAddRefUnknown(void* p) noexcept {
    if (!p) return nullptr;
    static_cast<IUnknown*>(p)->AddRef();
    return p;
}

ULONG ComReleaseUnknown(void* p) noexcept {
    if (!p) return 0;
    return static_cast<IUnknown*>(p)->Release();
}

#ifdef MESH_HYBRID_WITH_DXC
const std::vector<uint8_t>& MinimalDummyCs() noexcept {
    static const std::vector<uint8_t> blob = []() noexcept {
        std::vector<uint8_t> out;
        try {
            std::string err;
            if (mh::dxil::dxc::CompileHlsl("[numthreads(1,1,1)]\nvoid main() {}\n", L"cs_6_0", &out, &err) != 0) {
                out.clear();
            }
        } catch (...) {
            out.clear();
        }
        return out;
    }();
    return blob;
}
#endif

ID3D12PipelineState* CreateDummyComputePso(ID3D12Device* dev, ID3D12RootSignature* computeRs,
                                          const std::vector<uint8_t>* csHint,
                                          const EmuDeviceOps& ops) noexcept {
    if (!dev || !computeRs || !ops.createComputePso) return nullptr;
    bool deviceRemoved = false;
    auto tryOne = [&](const std::vector<uint8_t>& cs) -> ID3D12PipelineState* {
        if (cs.empty()) return nullptr;
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = computeRs;
        cd.CS.pShaderBytecode = cs.data();
        cd.CS.BytecodeLength = cs.size();
        ID3D12PipelineState* pso = nullptr;
        const HRESULT hr = ops.createComputePso(dev, &cd, IID_PPV_ARGS(&pso));
        if (FAILED(hr) || !pso) {
            if (pso) pso->Release();
            LogDriverPsoFailure("dummy_compute", "live", FAILED(hr) ? hr : E_FAIL, dev, std::string());
            if (IsDeviceRemovedHr(dev, hr)) deviceRemoved = true;
            return nullptr;
        }
        return pso;
    };
    if (csHint) {
        if (ID3D12PipelineState* p = tryOne(*csHint)) return p;
        if (deviceRemoved) return nullptr;
    }
#ifdef MESH_HYBRID_WITH_DXC
    try {
        if (ID3D12PipelineState* p = tryOne(MinimalDummyCs())) return p;
    } catch (...) {
    }
#endif
    (void)deviceRemoved;
    return nullptr;
}

struct StandinCollisionCtx {
    const EmuPso* emu = nullptr;
};

bool StandinCollides(uintptr_t addr, void* ctx) noexcept {
    const auto* c = static_cast<const StandinCollisionCtx*>(ctx);
    return IsPsoPointerCollision(reinterpret_cast<void*>(addr), c ? c->emu : nullptr);
}

void* AcquireStandinHandle(const std::shared_ptr<EmuPso>& emu, ID3D12Device2* dev,
                           ID3D12RootSignature* computeRs, ID3D12RootSignature* gfxRs, bool riidSupported,
                           bool isLine, const std::vector<uint8_t>* csHint, const EmuDeviceOps& ops) {
    if (!emu) return nullptr;

    if (SyntheticStandinEnabled() && riidSupported && gfxRs) {
        auto* si =
            new (std::nothrow) EmuStandInPso(static_cast<ID3D12Device*>(dev), gfxRs, ops.createGfxPso, isLine);
        if (!si) return nullptr;
        void* raw = static_cast<ID3D12PipelineState*>(si);
        if (RegisterPsoPointer(raw, emu)) return raw;
        ComReleaseUnknown(raw);
        return nullptr;
    }

    StandinCandidateEntry cands[6];
    size_t nc = 0;
    auto add = [&](StandInCandidate kind, ID3D12PipelineState* p) {
        if (!p) return;
        StandinCandidateEntry e;
        e.kind = kind;
        e.addr = reinterpret_cast<uintptr_t>(p);
        cands[nc++] = e;
    };
    add(StandInCandidate::kFastGfx, emu->fast.gfx.Get());
    add(StandInCandidate::kFastCs, emu->fast.cs.Get());
    add(StandInCandidate::kFallbackGfx, emu->fallback.gfx.Get());
    add(StandInCandidate::kFallbackCs, emu->fallback.cs.Get());
    add(StandInCandidate::kAsCs, emu->asCsPso.Get());
    add(StandInCandidate::kTier0Gfx, emu->tier0.gfx.Get());

    StandinCollisionCtx cctx{emu.get()};
    const bool dummyAvailable = computeRs != nullptr && ops.createComputePso != nullptr;
    const StandinPolicyResult pol =
        ChooseStandinPolicyExt(cands, nc, &StandinCollides, &cctx, riidSupported, dummyAvailable);
    switch (pol.choice) {
    case StandinPolicyChoice::kReal: {
        void* p = reinterpret_cast<void*>(pol.addr);
        if (!p) return nullptr;
        ComAddRefUnknown(p);
        if (!RegisterPsoPointer(p, emu)) {
            ComReleaseUnknown(p);
            return nullptr;
        }
        return p;
    }
    case StandinPolicyChoice::kDummy: {
        ComPtr<ID3D12PipelineState> dummy;
        dummy.Attach(CreateDummyComputePso(static_cast<ID3D12Device*>(dev), computeRs, csHint, ops));
        if (!dummy) return nullptr;
        ID3D12PipelineState* p = dummy.Get();
        if (IsPsoPointerCollision(static_cast<void*>(p), emu.get())) return nullptr;
        ComAddRefUnknown(static_cast<void*>(p));
        emu->extraStandPso = std::move(dummy);
        if (!RegisterPsoPointer(static_cast<void*>(p), emu)) {
            ComReleaseUnknown(static_cast<void*>(p));
            return nullptr;
        }
        return static_cast<void*>(p);
    }
    case StandinPolicyChoice::kFallbackStream:
    default: return nullptr;
    }
}

HRESULT TryCreateStreamFallback(const std::shared_ptr<EmuPso>& emu, ID3D12Device2* dev,
                                const std::vector<char>& baseStream, REFIID riid, void** out, bool isLine,
                                const EmuDeviceOps& ops) {
    if (!emu || !dev || !out || !ops.createGfxPso) return E_FAIL;
    const std::vector<uint8_t> nullVs = mh::dxil::NullVsBytecode();
    if (nullVs.empty()) return E_FAIL;
    std::vector<char> standBuf = baseStream;
    {
        D3D12_SHADER_BYTECODE vs{};
        vs.pShaderBytecode = nullVs.data();
        vs.BytecodeLength = nullVs.size();
        AppendSubobj(standBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vs);
        AppendSubobj(standBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                     isLine ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    }
    const uint64_t standKey = HashStandInKey(baseStream.data(), baseStream.size()) ^ (isLine ? 0x101ull : 0ull);
    HRESULT hr = E_FAIL;
    bool usedCache = false;
    if (PsoCacheDeviceState* pst = GetPsoCacheDeviceState(dev)) {
        std::vector<uint8_t> standBlobCopy;
        {
            std::lock_guard<std::mutex> plk(pst->mu);
            auto it = pst->standInBlobs.find(standKey);
            if (it != pst->standInBlobs.end() && !it->second.empty()) standBlobCopy = it->second;
        }
        if (!standBlobCopy.empty()) {
            std::vector<char> standCachedBuf = standBuf;
            D3D12_CACHED_PIPELINE_STATE cps{};
            cps.pCachedBlob = standBlobCopy.data();
            cps.CachedBlobSizeInBytes = standBlobCopy.size();
            AppendSubobj(standCachedBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, cps);
            const D3D12_PIPELINE_STATE_STREAM_DESC cd = MakeStreamDesc(standCachedBuf, standCachedBuf.size());
            hr = ops.createGfxPso(dev, &cd, riid, out);
            if (SUCCEEDED(hr) && out && *out) {
                usedCache = true;
            } else {
                if (out && *out) {
                    ComReleaseUnknown(*out);
                    *out = nullptr;
                }
                LogDriverPsoFailure("stream_fallback", "pso_cache", FAILED(hr) ? hr : E_FAIL, dev, std::string());
                if (IsDeviceRemovedHr(dev, hr)) return FAILED(hr) ? hr : E_FAIL;
            }
        }
    }
    if (!usedCache) {
        const D3D12_PIPELINE_STATE_STREAM_DESC standDesc = MakeStreamDesc(standBuf, standBuf.size());
        hr = ops.createGfxPso(dev, &standDesc, riid, out);
        if (SUCCEEDED(hr) && out && *out) {
            if (PsoCacheDeviceState* pst = GetPsoCacheDeviceState(dev)) {
                ID3D12PipelineState* standPsoPtr = nullptr;
                if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&standPsoPtr))) &&
                    standPsoPtr) {
                    ID3DBlob* cb = nullptr;
                    if (SUCCEEDED(standPsoPtr->GetCachedBlob(&cb)) && cb && cb->GetBufferSize() > 0) {
                        const uint8_t* p = static_cast<const uint8_t*>(cb->GetBufferPointer());
                        std::lock_guard<std::mutex> plk(pst->mu);
                        if (pst->standInBlobs.size() < 256 &&
                            pst->standInBlobs.find(standKey) == pst->standInBlobs.end()) {
                            pst->standInBlobs.emplace(standKey,
                                                      std::vector<uint8_t>(p, p + cb->GetBufferSize()));
                        }
                    }
                    if (cb) cb->Release();
                    standPsoPtr->Release();
                }
            }
        } else if (out && *out) {
            ComReleaseUnknown(*out);
            *out = nullptr;
        }
        if (FAILED(hr)) {
            LogDriverPsoFailure("stream_fallback", "live", hr, dev, std::string());
        }
    }
    if (FAILED(hr) || !out || !*out) {
        if (out && *out) {
            ComReleaseUnknown(*out);
            *out = nullptr;
        }
        return FAILED(hr) ? hr : E_FAIL;
    }
    void* raw = *out;
    ComAddRefUnknown(raw);
    ComPtr<ID3D12PipelineState> retained;
    retained.Attach(static_cast<ID3D12PipelineState*>(raw));
    emu->extraStandPso = std::move(retained);
    if (IsPsoPointerCollision(raw, emu.get()) || !RegisterPsoPointer(raw, emu)) {
        ComReleaseUnknown(raw);
        *out = nullptr;
        return E_FAIL;
    }
    return S_OK;
}
#endif  // MESH_HYBRID_WITH_DXIL

// Hito 6: crea bajo demanda la variante FALLBACK (CS+GFX) si se difirio en
// CreatePipelineState. Se invoca con EmuDevice::recordMu tomado (serializa por
// dispositivo); el mutex del propio DeferredFallback evita carreras residuo.
static bool EnsureFallbackVariant(EmuPso& e, const EmuDeviceOps& ops) noexcept {
#ifdef MESH_HYBRID_WITH_DXIL
    if (e.fallback.available) return true;
    if (!e.deferredFallback) return false;
    std::shared_ptr<DeferredFallback> df = e.deferredFallback;
    std::lock_guard<std::mutex> lk(df->mu);
    if (df->attempted) return e.fallback.available;
    df->attempted = true;
    const std::string layoutStr = df->layoutHashHex.empty() ? Hex64(df->layoutHash) : df->layoutHashHex;
    try {
        if (df->lazyLoadFromDisk && (df->csBytes.empty() || df->vsBytes.empty()) && !df->cacheRoot.empty()) {
            mh::dxil::FallbackBundleExpectation exp{};
            exp.layout_hash = df->layoutHash;
            exp.packed_attr = df->packedAttr;
            exp.bundle_crc = df->bundleCrc;
            exp.max_verts = df->maxVerts;
            exp.max_prims = df->maxPrims;
            exp.vertex_bytes = df->vertexBytes;
            exp.max_groups = df->maxGroups;
            exp.idx_region = df->idxRegion;
            std::vector<uint8_t> fcs;
            std::vector<uint8_t> fvs;
            std::string lerr;
            if (!mh::dxil::LoadFallbackBundleForParity(df->cacheRoot, exp, &fcs, &fvs, &lerr) ||
                fcs.empty() || fvs.empty()) {
                Diag("warn", "emu: fallback diferido bundle no validado layout=" + layoutStr +
                                 (lerr.empty() ? std::string() : " err=" + lerr) +
                                 " (fail-closed)");
                e.deferredFallback.reset();
                return false;
            }
            df->csBytes = std::move(fcs);
            df->vsBytes = std::move(fvs);
        }
        HRESULT hrCs = E_FAIL;
        ComPtr<ID3D12PipelineState> cs;
        cs.Attach(CreateCsPso(df->dev, df->computeRs, df->csBytes, hrCs, ops, df->layoutHash, df->bundleCrc,
                              mh::pso_cache::PsoStage::CsFallback, 0));
        if (!cs) {
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hrCs)));
            Diag("warn", std::string("emu: CreatePipelineState(emu_cs_fallback) hr=") + hrb +
                             " reason=emu_cs_fallback_failed layout=" + layoutStr +
                             " (no fatal; fallback diferido descartado)");
            e.deferredFallback.reset();
            return false;
        }
        HRESULT hrGfx = E_FAIL;
        ComPtr<ID3D12PipelineState> gfx;
        gfx.Attach(CreateGfxPso(df->dev, df->baseStream, df->psBytes, df->vsBytes, hrGfx, ops,
                                df->layoutHash, df->bundleCrc, mh::pso_cache::PsoStage::GfxFallback,
                                df->gfxAuxHash, df->podGfxStreamSafe, df->isLine, df->origRsFlags,
                                df->gfxRsFlags));
        if (!gfx) {
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hrGfx)));
            Diag("warn", std::string("emu: CreatePipelineState(emu_gfx_fallback) hr=") + hrb +
                             " reason=emu_gfx_fallback_failed layout=" + layoutStr +
                             " (no fatal; fallback diferido descartado)");
            e.deferredFallback.reset();
            return false;
        }
        e.fallback.cs = std::move(cs);
        e.fallback.gfx = std::move(gfx);
        e.fallback.maxVerts = df->maxVerts;
        e.fallback.maxPrims = df->maxPrims;
        e.fallback.maxGroups = df->maxGroups;
        e.fallback.idxRegion = df->idxRegion;
        e.fallback.vertexBytes = df->vertexBytes;
        e.fallback.indexSize = 4;
        e.fallback.compacted = false;
        e.fallback.indexR16 = false;
        e.fallback.flags = df->variantFlags;
        e.fallback.nanFree = false;
        e.fallback.available = true;
        e.deferredFallback.reset();
        Diag("info", "emu: fallback diferido creado layout=" + layoutStr + " deferred=1");
        return true;
    } catch (...) {
        Diag("warn", "emu: fallback diferido excepcion layout=" + layoutStr + " deferred=1");
        e.deferredFallback.reset();
        return false;
    }
#else
    (void)e;
    (void)ops;
    return false;
#endif
}

}  // namespace

// ===========================================================================
// API publica
// ===========================================================================
#ifdef MESH_HYBRID_TEST_HOOK_API
void SetBarrierFusionOverrideForTest(int value) noexcept {
    g_barrierFusionOverride.store(value < 0 ? -1 : (value == 0 ? 0 : 1), std::memory_order_release);
}
#endif
// Hotfix v0.10.8 (Bloque 3, paridad Rust cache.rs is_pso_variant_failed /
// mark_pso_variant_failed / should_log_pso_failure_detail). Testeables: `dev`
// solo se usa como clave de mapa sin desreferenciar.
namespace {
constexpr size_t kPsoFailureCacheCap = 16384u;
}

bool IsPsoVariantFailed(ID3D12Device* dev, uint64_t layoutHash, uint32_t stage, uint64_t auxHash) noexcept {
    try {
        if (!dev) return false;
        PsoCacheDeviceState* st = GetPsoCacheDeviceState(dev);
        if (!st) return false;
        std::lock_guard<std::mutex> lk(st->mu);
        return st->failedVariants.find(PsoFailureKey{layoutHash, auxHash, stage}) != st->failedVariants.end();
    } catch (...) {
        return false;
    }
}

void MarkPsoVariantFailed(ID3D12Device* dev, uint64_t layoutHash, uint32_t stage, uint64_t auxHash) noexcept {
    try {
        if (!dev) return;
        PsoCacheDeviceState* st = GetPsoCacheDeviceState(dev);
        if (!st) return;
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->failedVariants.size() < kPsoFailureCacheCap) {
            st->failedVariants.insert(PsoFailureKey{layoutHash, auxHash, stage});
        }
    } catch (...) {
    }
}

bool ShouldLogPsoFailureDetail(ID3D12Device* dev, uint64_t layoutHash, uint32_t stage,
                               uint64_t auxHash) noexcept {
    try {
        if (!dev) return true;
        PsoCacheDeviceState* st = GetPsoCacheDeviceState(dev);
        if (!st) return true;
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->failedDetailLogged.size() >= kPsoFailureCacheCap) return true;
        return st->failedDetailLogged.insert(PsoFailureKey{layoutHash, auxHash, stage}).second;
    } catch (...) {
        return true;
    }
}

bool IsDeviceRemovedHr(ID3D12Device* dev, HRESULT hr) noexcept {
    if (hr == DXGI_ERROR_DEVICE_REMOVED) return true;
    if (!dev) return false;
    try {
        const HRESULT rr = dev->GetDeviceRemovedReason();
        if (FAILED(rr)) return true;
    } catch (...) {
    }
    return false;
}

void LogDriverPsoFailure(const char* stage, const char* source, HRESULT hr, ID3D12Device* dev,
                         const std::string& layoutHex) noexcept {
    try {
        bool removed = false;
        const std::string rrField = RemovedReasonField(dev, removed);
        char hrb[16];
        std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
        std::string msg = std::string("emu: driver_pso_failure stage=") + (stage && *stage ? stage : "unknown") +
                          " source=" + (source && *source ? source : "unknown") + " hr=" + hrb + " (" +
                          HrSymbolicName(hr) + ")" + rrField;
        if (!layoutHex.empty()) msg += " layout=" + layoutHex;
        const bool deviceRemoved = removed || hr == DXGI_ERROR_DEVICE_REMOVED;
        Diag(deviceRemoved ? "error" : "warn", msg);
    } catch (...) {
    }
}

void LogDriverPsoFailureDetail(const char* stage, uint64_t layoutHash, const std::vector<char>& stream, size_t psLen,
                               uint32_t origRsFlags, uint32_t gfxRsFlags, ID3D12Device* dev,
                               uint64_t auxHash) noexcept {
    try {
        // Paridad Rust v0.10.8: early-return con captura off y dedupe a una
        // linea por (device, layout, stage, aux).
        if (!mh::CaptureIsEnabled()) return;
        uint32_t stageCode = 0;
        if (stage) {
            if (std::strcmp(stage, "cs_fast") == 0) stageCode = 0;
            else if (std::strcmp(stage, "cs_fallback") == 0) stageCode = 1;
            else if (std::strcmp(stage, "gfx_fast") == 0) stageCode = 2;
            else if (std::strcmp(stage, "gfx_fallback") == 0) stageCode = 3;
            else if (std::strcmp(stage, "as_cs") == 0) stageCode = 4;
            else if (std::strcmp(stage, "gfx_tier0") == 0) stageCode = 5;
        }
        if (!ShouldLogPsoFailureDetail(dev, layoutHash, stageCode, auxHash)) return;
        const uint8_t* p = stream.empty() ? nullptr : reinterpret_cast<const uint8_t*>(stream.data());
        const mh::StreamDiag diag = mh::InspectStreamBytes(p, stream.size());
        const std::string subobjs = diag.ok ? diag.description : std::string("invalid");
        const std::string flags = diag.flags.has_value() ? Hex32(*diag.flags) : std::string("none");
        char layoutb[24];
        std::snprintf(layoutb, sizeof layoutb, "%016llx", static_cast<unsigned long long>(layoutHash));
        char gfxb[16];
        std::snprintf(gfxb, sizeof gfxb, "0x%x", static_cast<unsigned>(gfxRsFlags));
        char origb[16];
        std::snprintf(origb, sizeof origb, "0x%x", static_cast<unsigned>(origRsFlags));
        // Paridad Rust v0.10.6 (Debug de Option<u32>): Some(n) / None.
        std::string il = "None";
        if (diag.inputLayoutElements.has_value())
            il = "Some(" + std::to_string(*diag.inputLayoutElements) + ")";
        const std::string msg = std::string("emu: driver_pso_failure_detail stage=") +
                                (stage && *stage ? stage : "unknown") + " layout=" + layoutb + " subobjs=[" +
                                subobjs + "] rs_flags=" + gfxb + " orig_rs_flags=" + origb + " flags=" + flags +
                                " ps_len=" + std::to_string(psLen) + " input_layout_elems=" + il;
        Diag("warn", msg);
    } catch (...) {
    }
}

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
    (void)AutoFastEnabled();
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

void OnDeviceCreated(ID3D12Device* dev) noexcept {
    try {
        if (!dev) return;
        PsoCacheDeviceState* st = GetPsoCacheDeviceState(dev);
        if (!st) return;
        std::lock_guard<std::mutex> lk(st->mu);
        if (!st->tried) InitPsoCacheLocked(dev, *st);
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

// Hotfix v0.10.9 (paridad Rust device_barycentrics_supported): consulta
// D3D12_FEATURE_D3D12_OPTIONS3 (feature id 21) con buffer de 20 B y lee
// BarycentricsSupported como i32 en offset 16. Cache per-device thread-safe;
// fallo de la consulta => false (conservador).
bool DeviceBarycentricsSupported(ID3D12Device* dev) noexcept {
    if (!dev) return false;
    try {
        {
            std::lock_guard<std::mutex> lk(g_capsMu);
            auto it = g_barycentrics.find(static_cast<void*>(dev));
            if (it != g_barycentrics.end()) return it->second;
        }
        unsigned char buf[20] = {};
        HRESULT hr = E_FAIL;
        try {
            hr = dev->CheckFeatureSupport(static_cast<D3D12_FEATURE>(21), buf, 20u);
        } catch (...) {
            hr = E_FAIL;
        }
        int32_t bary = 0;
        std::memcpy(&bary, buf + 16, sizeof(bary));
        const bool supported = SUCCEEDED(hr) && bary != 0;
        {
            std::lock_guard<std::mutex> lk(g_capsMu);
            if (!g_barycentrics.count(static_cast<void*>(dev)) && g_barycentrics.size() >= 64) {
                g_barycentrics.erase(g_barycentrics.begin());
            }
            g_barycentrics[static_cast<void*>(dev)] = supported;
        }
        return supported;
    } catch (...) {
        return false;
    }
}

#ifdef MESH_HYBRID_TEST_HOOK_API
void SetDeviceBarycentricsOverrideForTest(ID3D12Device* dev, int value) noexcept {
    if (!dev) return;
    try {
        std::lock_guard<std::mutex> lk(g_capsMu);
        if (value < 0) {
            g_barycentrics.erase(static_cast<void*>(dev));
        } else {
            g_barycentrics[static_cast<void*>(dev)] = (value != 0);
        }
    } catch (...) {
    }
}
void ResetPsBarycentricsCacheForTest() noexcept {
    try {
        std::lock_guard<std::mutex> lk(g_psBaryMu);
        g_psBarySanitizedCache.clear();
        g_psBaryWarned.clear();
    } catch (...) {
    }
}
#endif

// Hotfix v0.10.9 (paridad Rust sanitize_ps_for_device + cache.rs
// sanitize_ps_barycentrics_bytes): solo con device sin soporte, PS que declara
// SV_Barycentrics y sanitizado exitoso; cache global por fast_hash64(PS
// original). Used/failure nunca se cachean como fallo permanente; warn-once.
std::shared_ptr<const std::vector<uint8_t>> SanitizePsForDevice(
    ID3D12Device* dev, const std::vector<uint8_t>& psBytes) noexcept {
    try {
        if (psBytes.empty() || DeviceBarycentricsSupported(dev)) return nullptr;
#ifdef MESH_HYBRID_WITH_DXIL
        if (!mh::dxil::DxbcRequiresBarycentrics(psBytes)) return nullptr;
        const uint64_t key = mh::meta_index::FastHash64(psBytes.data(), psBytes.size());
        {
            std::lock_guard<std::mutex> lk(g_psBaryMu);
            auto it = g_psBarySanitizedCache.find(key);
            if (it != g_psBarySanitizedCache.end()) return it->second;
        }
        char keyHex[32];
        std::snprintf(keyHex, sizeof keyHex, "%016llx", static_cast<unsigned long long>(key));
        auto warnOnce = [&](const std::string& msg) {
            bool first = false;
            {
                std::lock_guard<std::mutex> lk(g_psBaryMu);
                if (g_psBaryWarned.size() < 65536u) first = g_psBaryWarned.insert(key).second;
                else first = true;
            }
            if (first) Diag("warn", msg);
        };
        const mh::dxil::PsBarycentricsResult res = mh::dxil::SanitizePsBarycentrics(psBytes);
        if (!res.ok) {
            warnOnce(std::string("emu: PS barycentrics sanitize fallo key=") + keyHex + ": " +
                     (res.err.empty() ? std::string("unknown") : res.err));
            return nullptr;
        }
        if (res.status == mh::dxil::PsBarycentricsStatus::Sanitized) {
            auto bytes = std::make_shared<const std::vector<uint8_t>>(res.bytes);
            {
                std::lock_guard<std::mutex> lk(g_psBaryMu);
                g_psBarySanitizedCache[key] = bytes;
            }
            Diag("info", std::string("emu: PS barycentrics sanitized key=") + keyHex + " len=" +
                             std::to_string(bytes->size()));
            return bytes;
        }
        if (res.status == mh::dxil::PsBarycentricsStatus::Used) {
            warnOnce(std::string("emu: PS usa SV_Barycentrics y el device no lo soporta; PS original key=") +
                     keyHex);
            return nullptr;
        }
        // NotBarycentric: no aplica.
        return nullptr;
#else
        (void)dev;
        return nullptr;
#endif
    } catch (...) {
        return nullptr;
    }
}

void SetRootSigApi(PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize,
                   PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createDeserializer) noexcept {
    std::unique_lock<std::shared_mutex> lk(g_apiMu);
    g_serializeVRS = serialize;
    g_createDeser = createDeserializer;
}

bool IsEmuPso(void* pso) noexcept {
    try {
        return FindEmuPso(pso) != nullptr;
    } catch (...) {
        return false;
    }
}

static bool ChooseAuxMode(uint32_t computeCost, uint32_t gfxCost, bool& offIsCbv) noexcept {
    if (static_cast<uint64_t>(computeCost) + kOverheadFull <= kRootSigBudget &&
        static_cast<uint64_t>(gfxCost) + kOverheadFull <= kRootSigBudget) {
        offIsCbv = false;
        return true;
    }
    if (static_cast<uint64_t>(computeCost) + kOverheadCompact <= kRootSigBudget &&
        static_cast<uint64_t>(gfxCost) + kOverheadCompact <= kRootSigBudget) {
        offIsCbv = true;
        return true;
    }
    return false;
}

static void MakeGfxVariantAttempt(const std::vector<D3D12_ROOT_PARAMETER1>& params,
                                  const std::vector<D3D12_STATIC_SAMPLER_DESC>& samplers, bool includeMesh,
                                  std::vector<D3D12_ROOT_PARAMETER1>& outParams, std::vector<int32_t>& outMap,
                                  uint32_t& outCost, std::vector<D3D12_STATIC_SAMPLER_DESC>& outSamplers) {
    auto keeps = [includeMesh](D3D12_SHADER_VISIBILITY vis) {
        if (includeMesh) {
            return vis == D3D12_SHADER_VISIBILITY_ALL || vis == D3D12_SHADER_VISIBILITY_PIXEL ||
                   vis == D3D12_SHADER_VISIBILITY_MESH || vis == D3D12_SHADER_VISIBILITY_AMPLIFICATION;
        }
        return vis == D3D12_SHADER_VISIBILITY_ALL || vis == D3D12_SHADER_VISIBILITY_PIXEL;
    };
    outParams.clear();
    outParams.reserve(params.size());
    outMap.assign(params.size(), -1);
    outCost = 0;
    for (size_t i = 0; i < params.size(); ++i) {
        const D3D12_ROOT_PARAMETER1& p = params[i];
        const D3D12_SHADER_VISIBILITY vis = p.ShaderVisibility;
        if (!keeps(vis)) continue;
        D3D12_ROOT_PARAMETER1 q = p;
        q.ShaderVisibility = RemapVis(vis);
        outMap[i] = static_cast<int32_t>(outParams.size());
        outParams.push_back(q);
        outCost = SatAddU32(outCost, RootCost(p));
    }
    outSamplers.clear();
    for (const D3D12_STATIC_SAMPLER_DESC& s : samplers) {
        const D3D12_SHADER_VISIBILITY vis = s.ShaderVisibility;
        if (!keeps(vis)) continue;
        D3D12_STATIC_SAMPLER_DESC q = s;
        q.ShaderVisibility = RemapVis(vis);
        outSamplers.push_back(q);
    }
}

// Hotfix v0.10.9 (paridad Rust root_sig.rs shrink_gfx_consts_to_cbv): convierte
// parametros 32BIT_CONSTANTS de >2 DW del variant GFX a root CBV (mismo
// reg/space, visibilidad remapeada, flags NONE), ordenados por ahorro
// descendente (empate por indice original ascendente), hasta que compute+GFX
// quepan en full/compacto. Registra (orig_idx, num_dwords) en gfxCbvShrink.
// Devuelve Some(off_is_cbv) si cupo, None si ni con todos los shrink cabe.
static std::optional<bool> ShrinkGfxConstsToCbv(const std::vector<D3D12_ROOT_PARAMETER1>& origParams,
                                                std::vector<D3D12_ROOT_PARAMETER1>& gfxParams,
                                                const std::vector<int32_t>& gfxParamMap, uint32_t& gfxCost,
                                                uint32_t computeCost,
                                                std::vector<std::pair<uint32_t, uint32_t>>& gfxCbvShrink) {
    if (static_cast<uint64_t>(computeCost) + kOverheadCompact > kRootSigBudget) return std::nullopt;
    struct Cand {
        uint32_t origIdx;
        size_t gfxIdx;
        uint32_t numDwords;
        uint32_t saving;
    };
    std::vector<Cand> cands;
    cands.reserve(origParams.size());
    for (size_t i = 0; i < origParams.size(); ++i) {
        const int32_t gi = i < gfxParamMap.size() ? gfxParamMap[i] : -1;
        if (gi < 0 || static_cast<size_t>(gi) >= gfxParams.size()) continue;
        const D3D12_ROOT_PARAMETER1& p = origParams[i];
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            const uint32_t n = p.Constants.Num32BitValues;
            if (n > 2u) cands.push_back(Cand{static_cast<uint32_t>(i), static_cast<size_t>(gi), n, n - 2u});
        }
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        if (a.saving != b.saving) return a.saving > b.saving;
        return a.origIdx < b.origIdx;
    });
    for (const Cand& c : cands) {
        D3D12_ROOT_PARAMETER1& gp = gfxParams[c.gfxIdx];
        if (gp.ParameterType != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) continue;
        const UINT reg = gp.Constants.ShaderRegister;
        const UINT space = gp.Constants.RegisterSpace;
        D3D12_ROOT_PARAMETER1 q{};
        q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        q.Descriptor.ShaderRegister = reg;
        q.Descriptor.RegisterSpace = space;
        q.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
        q.ShaderVisibility = gp.ShaderVisibility;
        gp = q;
        gfxCost = gfxCost > c.saving ? (gfxCost - c.saving) : 0u;
        gfxCbvShrink.emplace_back(c.origIdx, c.numDwords);
        bool mode = false;
        if (ChooseAuxMode(computeCost, gfxCost, mode)) return mode;
    }
    return std::nullopt;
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

        std::vector<D3D12_ROOT_PARAMETER1> params;
        if (d.NumParameters) params.assign(d.pParameters, d.pParameters + d.NumParameters);
        std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
        if (d.NumStaticSamplers) samplers.assign(d.pStaticSamplers, d.pStaticSamplers + d.NumStaticSamplers);

        // M5: solo se reescriben en caliente root signatures con visibilidad
        // MESH/AMPLIFICATION real (patron MeshEmu). Las RS mixtas ALL se dejan
        // intactas salvo en la ruta perezosa (requireMeshVisibility=false).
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

        std::vector<RsParamLayout> origLayouts;
        origLayouts.reserve(params.size());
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
            origLayouts.push_back(pl);
        }

        // Variante compute: conserva ALL|MESH|AMP y los remapea a ALL.
        std::vector<int32_t> computeParamMap(params.size(), -1);
        std::vector<D3D12_ROOT_PARAMETER1> computeParams;
        computeParams.reserve(params.size());
        uint32_t computeCost = 0;
        for (size_t i = 0; i < params.size(); ++i) {
            const D3D12_ROOT_PARAMETER1& p = params[i];
            const D3D12_SHADER_VISIBILITY vis = p.ShaderVisibility;
            if (vis == D3D12_SHADER_VISIBILITY_ALL || vis == D3D12_SHADER_VISIBILITY_MESH ||
                vis == D3D12_SHADER_VISIBILITY_AMPLIFICATION) {
                D3D12_ROOT_PARAMETER1 q = p;
                q.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                computeParamMap[i] = static_cast<int32_t>(computeParams.size());
                computeParams.push_back(q);
                computeCost = SatAddU32(computeCost, RootCost(p));
            }
        }
        std::vector<D3D12_STATIC_SAMPLER_DESC> computeSamplers;
        for (const D3D12_STATIC_SAMPLER_DESC& s : samplers) {
            if (s.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL ||
                s.ShaderVisibility == D3D12_SHADER_VISIBILITY_MESH ||
                s.ShaderVisibility == D3D12_SHADER_VISIBILITY_AMPLIFICATION) {
                D3D12_STATIC_SAMPLER_DESC cs = s;
                cs.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                computeSamplers.push_back(cs);
            }
        }

        // GFX intento 1: ALL+PIXEL+MESH/AMP (remapeando MESH->VERTEX, AMP->HULL).
        // Si no cabe, encoge 32BIT_CONSTANTS >2 DW a root CBV conservando todos
        // los params/visibilidades. Solo si aun no cabe, intento 2 sin MESH/AMP.
        std::vector<D3D12_ROOT_PARAMETER1> gfxParams;
        std::vector<int32_t> gfxParamMap;
        uint32_t gfxCost = 0;
        std::vector<D3D12_STATIC_SAMPLER_DESC> gfxSamplers;
        MakeGfxVariantAttempt(params, samplers, true, gfxParams, gfxParamMap, gfxCost, gfxSamplers);
        std::vector<std::pair<uint32_t, uint32_t>> gfxCbvShrink;
        bool offIsCbv = false;
        if (ChooseAuxMode(computeCost, gfxCost, offIsCbv)) {
            // cabe directo en intento 1
        } else if (const auto mode = ShrinkGfxConstsToCbv(params, gfxParams, gfxParamMap, gfxCost, computeCost,
                                                          gfxCbvShrink)) {
            offIsCbv = *mode;
        } else {
            MakeGfxVariantAttempt(params, samplers, false, gfxParams, gfxParamMap, gfxCost, gfxSamplers);
            gfxCbvShrink.clear();
            if (ChooseAuxMode(computeCost, gfxCost, offIsCbv)) {
                // cabe directo en intento 2
            } else if (const auto mode2 = ShrinkGfxConstsToCbv(params, gfxParams, gfxParamMap, gfxCost,
                                                               computeCost, gfxCbvShrink)) {
                offIsCbv = *mode2;
            } else {
                out = RootSigRewrite{};
                return false;
            }
        }

        // Bloque auxiliar comun: u0 UAV, t0 SRV (reg 0), t1 SRV (reg 1), b0
        // (6 root constants en modo full; root CBV en modo compact).
        D3D12_ROOT_PARAMETER1 uav{};
        uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        uav.Descriptor = {0, kEmuSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        uav.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_PARAMETER1 srv = uav;
        srv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        D3D12_ROOT_PARAMETER1 argsSrv = srv;
        argsSrv.Descriptor.ShaderRegister = 1;
        D3D12_ROOT_PARAMETER1 off{};
        if (offIsCbv) {
            off.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            off.Descriptor = {0, kEmuSpace, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
        } else {
            off.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            off.Constants = {0, kEmuSpace, kEmuOffDwords};
        }
        off.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        out.emuUav = static_cast<int>(computeParams.size());
        computeParams.push_back(uav);
        computeParams.push_back(srv);
        out.emuArgsCompute = static_cast<int>(computeParams.size());
        computeParams.push_back(argsSrv);
        out.emuOffCompute = static_cast<int>(computeParams.size());
        computeParams.push_back(off);

        gfxParams.push_back(uav);
        out.emuSrv = static_cast<int>(gfxParams.size());
        gfxParams.push_back(srv);
        out.emuArgsGfx = static_cast<int>(gfxParams.size());
        gfxParams.push_back(argsSrv);
        out.emuOffGfx = static_cast<int>(gfxParams.size());
        gfxParams.push_back(off);

        const uint32_t origFlags = static_cast<uint32_t>(d.Flags);
        const uint32_t cflagsVal =
            origFlags & (static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) |
                         static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED));
        const D3D12_ROOT_SIGNATURE_FLAGS cflags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(cflagsVal);
        D3D12_ROOT_SIGNATURE_DESC1 cd{};
        cd.NumParameters = static_cast<UINT>(computeParams.size());
        cd.pParameters = computeParams.data();
        cd.NumStaticSamplers = static_cast<UINT>(computeSamplers.size());
        cd.pStaticSamplers = computeSamplers.empty() ? nullptr : computeSamplers.data();
        cd.Flags = cflags;
        std::string cerr;
        if (!SerializeDesc1(serialize, cd, out.computeBlob, &cerr)) {
            Diag("warn", "emu: root signature compute variant fallo: " + cerr);
            out = RootSigRewrite{};
            return false;
        }

        const uint32_t gflagsVal = GfxRootSignatureFlags(origFlags);
        const D3D12_ROOT_SIGNATURE_FLAGS gflags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(gflagsVal);
        D3D12_ROOT_SIGNATURE_DESC1 gd{};
        gd.NumParameters = static_cast<UINT>(gfxParams.size());
        gd.pParameters = gfxParams.data();
        gd.NumStaticSamplers = static_cast<UINT>(gfxSamplers.size());
        gd.pStaticSamplers = gfxSamplers.empty() ? nullptr : gfxSamplers.data();
        gd.Flags = gflags;
        std::string gerr;
        if (!SerializeDesc1(serialize, gd, out.gfxBlob, &gerr)) {
            Diag("warn", "emu: root signature gfx variant fallo: " + gerr);
            out = RootSigRewrite{};
            return false;
        }
        out.rewriteGfx = true;
        out.numParams = d.NumParameters;
        out.offIsCbv = offIsCbv;
        out.origFlags = origFlags;
        out.gfxFlags = gflagsVal;
        out.computeFlags = cflagsVal;
        out.gfxParamMap = std::move(gfxParamMap);
        out.computeParamMap = std::move(computeParamMap);
        out.gfxCbvShrink = std::move(gfxCbvShrink);
        out.params = std::move(origLayouts);
        return true;
    } catch (...) {
        out = RootSigRewrite{};
        return false;
    }
}

bool BuildRootSignatureVariants(const void* blob, SIZE_T len, RootSigRewrite& out,
                                bool requireMeshVisibility) noexcept {
    return BuildRootSignatureVariantsInternal(blob, len, requireMeshVisibility, out);
}

bool BuildHostRootSignatureBlob(const void* blob, SIZE_T len, std::vector<uint8_t>& out) noexcept {
    try {
        out.clear();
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
        if (FAILED(hr) || !des) return false;
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
        hr = des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd);
        if (FAILED(hr) || !vd) return false;
        const D3D12_ROOT_SIGNATURE_DESC1& d = vd->Desc_1_1;
        if ((d.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) != 0) return false;
        if (d.NumParameters > 64 || (d.NumParameters && !d.pParameters) || d.NumStaticSamplers > 64 ||
            (d.NumStaticSamplers && !d.pStaticSamplers))
            return false;

        std::vector<D3D12_ROOT_PARAMETER1> params;
        if (d.NumParameters) params.assign(d.pParameters, d.pParameters + d.NumParameters);
        std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
        if (d.NumStaticSamplers) samplers.assign(d.pStaticSamplers, d.pStaticSamplers + d.NumStaticSamplers);
        for (D3D12_ROOT_PARAMETER1& p : params) p.ShaderVisibility = RemapVis(p.ShaderVisibility);
        for (D3D12_STATIC_SAMPLER_DESC& s : samplers) s.ShaderVisibility = RemapVis(s.ShaderVisibility);
        const D3D12_ROOT_SIGNATURE_FLAGS flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
            GfxRootSignatureFlags(static_cast<uint32_t>(d.Flags)));
        D3D12_ROOT_SIGNATURE_DESC1 hd{};
        hd.NumParameters = static_cast<UINT>(params.size());
        hd.pParameters = params.empty() ? nullptr : params.data();
        hd.NumStaticSamplers = static_cast<UINT>(samplers.size());
        hd.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
        hd.Flags = flags;
        std::string herr;
        if (!SerializeDesc1(serialize, hd, out, &herr)) {
            out.clear();
            return false;
        }
        return !out.empty();
    } catch (...) {
        out.clear();
        return false;
    }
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

static void FillRsOriginalIdentity(RsEmuInfo& info, const void* originalBlob, SIZE_T originalLen,
                                   const RootSigRewrite& rw) {
    if (!originalBlob || !originalLen) return;
    std::vector<uint8_t> canonical;
    const bool haveCanonical = CanonicalRootSigBlob(originalBlob, originalLen, canonical);
    const void* idPtr = haveCanonical ? static_cast<const void*>(canonical.data()) : originalBlob;
    const SIZE_T idLen = haveCanonical ? static_cast<SIZE_T>(canonical.size()) : originalLen;
    info.originalHashHex = mh::Sha256Hex(idPtr, idLen);
    info.originalHash64 = mh::Sha256First8Le(idPtr, idLen);
    if (idLen <= (4u << 20)) {
        const uint8_t* p = static_cast<const uint8_t*>(idPtr);
        info.originalBlob.assign(p, p + idLen);
    }
    if (mh::DumpIsEnabled()) {
        // Hito 4 opt-in: sidecar <hash16>.orig.bin para mesh_warmer.
        mh::QueueRsSidecar(info.originalHash64, "orig", idPtr, idLen);
        if (!rw.gfxBlob.empty())
            mh::QueueRsSidecar(info.originalHash64, "gfx", rw.gfxBlob.data(), rw.gfxBlob.size());
        if (!rw.computeBlob.empty())
            mh::QueueRsSidecar(info.originalHash64, "compute", rw.computeBlob.data(), rw.computeBlob.size());
    }
}

static void ApplyRsRewriteFields(RsEmuInfo& info, uint32_t nodeMask, const RootSigRewrite& rw) {
    info.nodeMask = nodeMask;
    info.numParams = rw.numParams;
    info.origFlags = rw.origFlags;
    info.gfxFlags = rw.gfxFlags;
    info.emuUav = rw.emuUav;
    info.emuSrv = rw.emuSrv;
    info.emuArgsGfx = rw.emuArgsGfx;
    info.emuArgsCompute = rw.emuArgsCompute;
    info.emuOffGfx = rw.emuOffGfx;
    info.emuOffCompute = rw.emuOffCompute;
    info.offIsCbv = rw.offIsCbv;
    info.gfxParamMap = rw.gfxParamMap;
    info.computeParamMap = rw.computeParamMap;
    info.gfxCbvShrink = rw.gfxCbvShrink;
    info.params = rw.params;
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
        FillRsOriginalIdentity(*info, originalBlob, originalLen, rw);
        ApplyRsRewriteFields(*info, nodeMask, rw);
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

void RegisterRootSignatureExt(void* rsOriginal, UINT nodeMask, const void* originalBlob, SIZE_T originalLen,
                              const RootSigRewrite& rw, ID3D12RootSignature* gfxAuxRs,
                              ID3D12RootSignature* computeAuxRs) noexcept {
    // RAII: adopta una referencia de cada aux (o null) y la libera si hay
    // excepcion o si el registro se degrada a variantes deshabilitadas.
    struct AuxGuard {
        ID3D12RootSignature* p = nullptr;
        explicit AuxGuard(ID3D12RootSignature* x) noexcept : p(x) {}
        ~AuxGuard() {
            if (p) p->Release();
        }
        ID3D12RootSignature* Release() noexcept {
            ID3D12RootSignature* x = p;
            p = nullptr;
            return x;
        }
    } gfxGuard(gfxAuxRs), compGuard(computeAuxRs);
    try {
        if (!rsOriginal) return;  // los guards liberan los aux recibidos
        auto info = std::make_shared<RsEmuInfo>();
        FillRsOriginalIdentity(*info, originalBlob, originalLen, rw);
        ApplyRsRewriteFields(*info, nodeMask, rw);
        // El juego es dueno de rsOriginal; el proxy retiene una referencia para
        // que la direccion del registro no se recicle durante la vida del proceso.
        info->gameRsRetained.AttachAddRef(static_cast<ID3D12RootSignature*>(rsOriginal));
        const bool auxOk = rw.rewriteGfx && rw.emuUav >= 0 && rw.emuSrv >= 0 && rw.emuArgsGfx >= 0 &&
                           rw.emuArgsCompute >= 0 && rw.emuOffGfx >= 0 && rw.emuOffCompute >= 0 &&
                           gfxGuard.p != nullptr && compGuard.p != nullptr;
        if (auxOk) {
            info->gfxVariantRs.Attach(gfxGuard.Release());
            info->computeRs.Attach(compGuard.Release());
            info->mesh = true;
            info->variantsBuilt = true;
            info->variantsDisabled = false;
        } else {
            // Variantes no disponibles: emulacion deshabilitada sin fallar la
            // creacion del juego; los guards liberan cualquier aux parcial.
            info->mesh = false;
            info->variantsBuilt = false;
            info->variantsDisabled = true;
        }
        RsState& st = RsS();
        std::unique_lock<std::shared_mutex> lk(st.mu);
        if (!st.map.count(rsOriginal) && st.map.size() >= 8192) st.map.erase(st.map.begin());
        st.map[rsOriginal] = std::move(info);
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
    if (info->variantsDisabled) return false;
    if (info->variantsBuilt && info->gfxVariantRs && info->computeRs && info->emuUav >= 0 &&
        info->emuSrv >= 0 && info->emuArgsGfx >= 0 && info->emuArgsCompute >= 0 && info->emuOffGfx >= 0 &&
        info->emuOffCompute >= 0)
        return true;
    if (info->originalBlob.empty() || !ops.createRootSignature || !dev) return false;
    RootSigRewrite rw;
    if (!BuildRootSignatureVariantsInternal(info->originalBlob.data(), info->originalBlob.size(),
                                            /*requireMeshVisibility=*/false, rw))
        return false;
    if (!rw.rewriteGfx || rw.gfxBlob.empty() || rw.computeBlob.empty() || rw.emuUav < 0 || rw.emuSrv < 0 ||
        rw.emuArgsGfx < 0 || rw.emuArgsCompute < 0 || rw.emuOffGfx < 0 || rw.emuOffCompute < 0)
        return false;
    // Hito 7 Fase 2: deduplicar RS auxiliares por (device, originalHash64).
    ID3D12RootSignature* gfx = nullptr;
    ID3D12RootSignature* comp = nullptr;
    bool reusedRs = false;
    if (info->originalHash64 != 0) {
        if (PsoCacheDeviceState* pst = GetPsoCacheDeviceState(dev)) {
            std::lock_guard<std::mutex> plk(pst->mu);
            auto it = pst->rsCache.find(info->originalHash64);
            if (it != pst->rsCache.end() && it->second.first && it->second.second) {
                gfx = it->second.first.Get();
                comp = it->second.second.Get();
                gfx->AddRef();
                comp->AddRef();
                reusedRs = true;
            }
        }
    }
    if (!reusedRs) {
        HRESULT hr = ops.createRootSignature(dev, info->nodeMask, rw.gfxBlob.data(), rw.gfxBlob.size(), IID_PPV_ARGS(&gfx));
        if (FAILED(hr) || !gfx) {
            if (gfx) gfx->Release();
            char msg[128];
            snprintf(msg, sizeof msg, "emu: EnsureRsVariants gfx RS fallo 0x%08x", (unsigned)hr);
            Diag("warn", msg);
            return false;
        }
        hr = ops.createRootSignature(dev, info->nodeMask, rw.computeBlob.data(), rw.computeBlob.size(), IID_PPV_ARGS(&comp));
        if (FAILED(hr) || !comp) {
            if (comp) comp->Release();
            gfx->Release();
            char msg[128];
            snprintf(msg, sizeof msg, "emu: EnsureRsVariants compute RS fallo 0x%08x", (unsigned)hr);
            Diag("warn", msg);
            return false;
        }
        if (info->originalHash64 != 0) {
            if (PsoCacheDeviceState* pst = GetPsoCacheDeviceState(dev)) {
                std::lock_guard<std::mutex> plk(pst->mu);
                auto& slot = pst->rsCache[info->originalHash64];
                if (!slot.first || !slot.second) {
                    slot.first.AttachAddRef(gfx);
                    slot.second.AttachAddRef(comp);
                }
            }
        }
    }
    info->gfxVariantRs.Attach(gfx);
    info->computeRs.Attach(comp);
    info->numParams = rw.numParams;
    info->origFlags = rw.origFlags;
    info->gfxFlags = rw.gfxFlags;
    info->emuUav = rw.emuUav;
    info->emuSrv = rw.emuSrv;
    info->emuArgsGfx = rw.emuArgsGfx;
    info->emuArgsCompute = rw.emuArgsCompute;
    info->emuOffGfx = rw.emuOffGfx;
    info->emuOffCompute = rw.emuOffCompute;
    info->offIsCbv = rw.offIsCbv;
    info->gfxParamMap = rw.gfxParamMap;
    info->computeParamMap = rw.computeParamMap;
    info->gfxCbvShrink = rw.gfxCbvShrink;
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
        if (!out) return E_POINTER;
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
                         BuildPsoFailureFlags(0u, true), true, 0, false,
                         "invalid_ms_bytecode");
            track::OnPsoCreated(nullptr, desc, E_INVALIDARG);
            return E_INVALIDARG;
        }
        if (!bcOk(ps) || !bcOk(as)) {
            const uint8_t* mp = static_cast<const uint8_t*>(ms->pShaderBytecode);
            const std::string mh = mh::Sha256Hex(mp, ms->BytecodeLength);
            QueueFailure(mh, std::string(), std::string(), static_cast<int32_t>(E_INVALIDARG),
                         "CreatePipelineState(invalid_ps_as_bytecode)", std::string(), std::string(),
                         BuildPsoFailureFlags(0u, true), true, 0, false,
                         !bcOk(ps) ? "invalid_ps_bytecode" : "invalid_as_bytecode");
            track::OnPsoCreated(nullptr, desc, E_INVALIDARG);
            return E_INVALIDARG;
        }
        if (!ops.createGfxPso || !ops.createComputePso) return E_FAIL;

        // Si el device queda removido, abortar sin mas llamadas al driver.
        auto AbortIfDeviceRemoved = [&](HRESULT hrIn) -> HRESULT {
            if (!IsDeviceRemovedHr(dev, hrIn)) return S_OK;
            HRESULT cause = DXGI_ERROR_DEVICE_REMOVED;
            if (dev) {
                try {
                    const HRESULT rr = dev->GetDeviceRemovedReason();
                    if (FAILED(rr)) cause = rr;
                } catch (...) {
                }
            }
            if (out) *out = nullptr;
            track::OnPsoCreated(nullptr, desc, cause);
            return cause;
        };

        const bool prof = ProfilePsoEnabled();
        const double pt0 = prof ? QpcNowMs() : 0.0;

        const uint8_t* msPtr = static_cast<const uint8_t*>(ms->pShaderBytecode);
        const size_t msLen = static_cast<size_t>(ms->BytecodeLength);
        const uint8_t* psPtr = (ps && ps->pShaderBytecode && ps->BytecodeLength)
                                   ? static_cast<const uint8_t*>(ps->pShaderBytecode)
                                   : nullptr;
        const size_t psLen = psPtr ? static_cast<size_t>(ps->BytecodeLength) : 0u;
        const uint8_t* asPtr = (as && as->pShaderBytecode && as->BytecodeLength)
                                   ? static_cast<const uint8_t*>(as->pShaderBytecode)
                                   : nullptr;
        const size_t asLen = asPtr ? static_cast<size_t>(as->BytecodeLength) : 0u;
        const bool hasAs = asLen > 0u;

        // Hotfix v0.10.9 (paridad Rust engine.rs ps_sanitized_early):
        // Barycentrics se consulta una vez por device; si no soporta y la PS
        // declara SV_Barycentrics se sanitiza antes de cualquier intento GFX.
        // Las busquedas de meta_index usan SIEMPRE el PS original (psPtr).
        std::vector<uint8_t> psRawEarly;
        if (psPtr) psRawEarly.assign(psPtr, psPtr + psLen);
        const std::shared_ptr<const std::vector<uint8_t>> psSanitizedEarly =
            SanitizePsForDevice(static_cast<ID3D12Device*>(dev), psRawEarly);
        const bool psSanitizedEarlyApplied = psSanitizedEarly != nullptr;
        const uint8_t* psGfxPtr = psSanitizedEarlyApplied ? psSanitizedEarly->data() : psPtr;
        const size_t psGfxLen = psSanitizedEarlyApplied ? psSanitizedEarly->size() : psLen;
        const uint64_t zeroParseAuxMix = psSanitizedEarlyApplied ? kSanitizedPsAuxMix : 0ull;

        // Root signature original y variantes (deduplicadas O(1) por originalHash64).
        ID3D12RootSignature* rs = sv.rootSignature();
        std::shared_ptr<RsEmuInfo> rsInfo = GetRsInfo(rs);
        const bool rsFound = rsInfo != nullptr;
        const uint64_t rootSigHash64 = rsFound ? rsInfo->originalHash64 : 0;
        const std::string rootSigHex = rsFound ? rsInfo->originalHashHex : std::string();

        const bool rsReady = EnsureRsVariants(dev, rsInfo, ops);
        ID3D12RootSignature* gameRs = rs;
        ID3D12RootSignature* gfxVariantRs = rsReady && rsInfo ? rsInfo->gfxVariantRs.Get() : nullptr;
        ID3D12RootSignature* computeVariantRs = rsReady && rsInfo ? rsInfo->computeRs.Get() : nullptr;
        const int emuUav = rsReady && rsInfo ? rsInfo->emuUav : -1;
        const int emuSrv = rsReady && rsInfo ? rsInfo->emuSrv : -1;
        const int emuArgsGfx = rsReady && rsInfo ? rsInfo->emuArgsGfx : -1;
        const int emuArgsCompute = rsReady && rsInfo ? rsInfo->emuArgsCompute : -1;
        const int emuOffGfx = rsReady && rsInfo ? rsInfo->emuOffGfx : -1;
        const int emuOffCompute = rsReady && rsInfo ? rsInfo->emuOffCompute : -1;
        const bool offIsCbv = rsReady && rsInfo ? rsInfo->offIsCbv : false;
        const uint32_t origRsFlags = rsInfo ? rsInfo->origFlags : 0u;
        const uint32_t gfxRsFlags = rsInfo ? rsInfo->gfxFlags : 0u;
        auto gfxMapCopy = [&]() {
            return rsReady && rsInfo ? std::make_shared<const std::vector<int32_t>>(rsInfo->gfxParamMap)
                                     : std::shared_ptr<const std::vector<int32_t>>();
        };
        auto computeMapCopy = [&]() {
            return rsReady && rsInfo ? std::make_shared<const std::vector<int32_t>>(rsInfo->computeParamMap)
                                     : std::shared_ptr<const std::vector<int32_t>>();
        };
        auto gfxShrinkCopy = [&]() {
            return rsReady && rsInfo
                       ? std::make_shared<const std::vector<std::pair<uint32_t, uint32_t>>>(rsInfo->gfxCbvShrink)
                       : std::shared_ptr<const std::vector<std::pair<uint32_t, uint32_t>>>();
        };

        std::wstring cacheRootSnapshot;
        {
            std::lock_guard<std::mutex> lk(g_pathMu);
            cacheRootSnapshot = g_cacheRoot;
        }

        // Stream base para stand-in (conserva la RS del juego) y para el PSO
        // gfx emulado (sustituye ROOT_SIGNATURE por la variante gfx del proxy).
        MeshStreamParts streamParts;
        SplitMeshPipelineStream(sv, streamParts);
        std::vector<char>& baseStream = streamParts.baseStream;
        std::vector<char>& emuBaseStream = streamParts.emuBaseStream;
        const std::vector<char>& podBaseStream = streamParts.podBaseStream;
        const bool podGfxStreamSafe = streamParts.podGfxStreamSafe;
        if (gfxVariantRs) {
            AppendSubobj(emuBaseStream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, gfxVariantRs);
        }

        // -------------------------------------------------------------------
        // Hito 8A: Zero-Parse O(1) fast path via `meta_index.bin` (MHMI v1).
        // Ante hit: salta 100% SHA-256, parseo DXIL, ms_meta, ConvertMs y DXC.
        // -------------------------------------------------------------------
        const bool riidSupported = IsSupportedPsoRiid(riid);
        HRESULT zeroParseAbortHr = S_OK;
        std::string zeroParseAbortLayout;
        if (podGfxStreamSafe && rsReady && rootSigHash64 != 0u && gfxVariantRs && computeVariantRs &&
            riidSupported && !hasAs) {
            std::shared_ptr<mh::meta_index::MetaIndexTable> metaTbl;
            if (PsoCacheDeviceState* pst = GetPsoCacheDeviceState(dev)) {
                std::lock_guard<std::mutex> plk(pst->mu);
                metaTbl = pst->metaIndex;
            }
            if (metaTbl) {
                const uint64_t msFast = mh::meta_index::FastHash64(msPtr, msLen);
                const uint64_t psFast = psPtr ? mh::meta_index::FastHash64(psPtr, psLen) : 0ull;
                const uint64_t asFast = asPtr ? mh::meta_index::FastHash64(asPtr, asLen) : 0ull;
                const uint64_t gfxFast = mh::meta_index::FastHash64(podBaseStream.data(), podBaseStream.size());
                mh::meta_index::MetaIndexQuery q;
                q.stream_hash64 = mh::meta_index::ComputeStreamFastHash(
                    asFast, msFast, psFast, rootSigHash64, gfxFast, 0u);
                q.ms_fast_hash = msFast;
                q.ps_fast_hash = psFast;
                q.as_fast_hash = asFast;
                q.gfx_state_fast_hash = gfxFast;
                q.root_sig_hash64 = rootSigHash64;
                q.ms_len = static_cast<uint32_t>(msLen);
                q.ps_len = static_cast<uint32_t>(psLen);
                q.as_len = static_cast<uint32_t>(asLen);
                q.gfx_state_len = static_cast<uint32_t>(podBaseStream.size());

                if (const mh::meta_index::MetaIndexEntry* mi = metaTbl->Lookup(q)) {
                    const uint64_t gfxAuxHashZ = mi->gfx_aux_hash ^ zeroParseAuxMix;
                    const bool native16 = GetDeviceNative16(dev);
                    const bool psBlocked = !native16 && mi->HasFlag(mh::meta_index::entry_flags::kPsNeedsNative16);
                    const bool fastOk = !psBlocked &&
                                        mi->HasFlag(mh::meta_index::entry_flags::kFastAvailable) &&
                                        mi->HasFlag(mh::meta_index::entry_flags::kHasRegistryEntry) &&
                                        mi->HasFlag(mh::meta_index::entry_flags::kUseFastPath) &&
                                        mi->bundle_crc32 != 0u;
                    const std::vector<uint8_t>* fastCs =
                        fastOk ? metaTbl->Blob(mi->fast_cs_blob_idx) : nullptr;
                    const std::vector<uint8_t>* fastVs =
                        fastOk ? metaTbl->Blob(mi->fast_vs_blob_idx) : nullptr;
                    if (fastCs && fastVs && !fastCs->empty() && !fastVs->empty()) {
                        ComPtr<ID3D12PipelineState> csPso;
                        ComPtr<ID3D12PipelineState> gfxPso;
                        ComPtr<ID3D12PipelineState> tier0Pso;
                        const std::vector<uint8_t>* tier0Blob =
                            (mi->HasFlag(mh::meta_index::entry_flags::kTier0Available) &&
                             mi->tier0_vs_crc32 != 0u &&
                             mi->tier0_vs_blob_idx != mh::meta_index::kNoBlob)
                                ? metaTbl->Blob(mi->tier0_vs_blob_idx)
                                : nullptr;
                        if (tier0Blob && tier0Blob->empty()) tier0Blob = nullptr;
                        bool csFromRamDedup = false;
                        const CsPsoCacheKey csKey{reinterpret_cast<uintptr_t>(computeVariantRs),
                                                  mi->fast_cs_crc32,
                                                  static_cast<uint32_t>(fastCs->size())};
                        if (PsoCacheDeviceState* pst = GetPsoCacheDeviceState(dev)) {
                            ID3D12PipelineLibrary1* rawLib = nullptr;
                            {
                                std::lock_guard<std::mutex> plk(pst->mu);
                                if (auto cit = pst->csPsoCache.find(csKey);
                                    cit != pst->csPsoCache.end() && cit->second) {
                                    csPso.AttachAddRef(cit->second.Get());
                                    csFromRamDedup = true;
                                }
                                if (pst->pipeLib) {
                                    rawLib = pst->pipeLib.Get();
                                    rawLib->AddRef();
                                }
                            }
                            if (rawLib) {
                                ComPtr<ID3D12PipelineLibrary1> lib;
                                lib.Attach(rawLib);
                                if (!csPso &&
                                    !IsPsoVariantFailed(dev, mi->layout_hash,
                                                        static_cast<uint32_t>(mh::pso_cache::PsoStage::CsFast), 0ull)) {
                                    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
                                    cd.pRootSignature = computeVariantRs;
                                    cd.CS.pShaderBytecode = fastCs->data();
                                    cd.CS.BytecodeLength = fastCs->size();
                                    const std::wstring key = mh::pipeline_lib::MakePipelineKey(
                                        mi->layout_hash,
                                        static_cast<uint32_t>(mh::pso_cache::PsoStage::CsFast),
                                        mi->bundle_crc32, 0ull);
                                    ID3D12PipelineState* rawCs = nullptr;
                                    const HRESULT lhr =
                                        lib->LoadComputePipeline(key.c_str(), &cd, IID_PPV_ARGS(&rawCs));
                                    if (SUCCEEDED(lhr) && rawCs) {
                                        csPso.Attach(rawCs);
                                        std::lock_guard<std::mutex> plk(pst->mu);
                                        if (pst->csPsoCache.size() < 1024u) {
                                            pst->csPsoCache[csKey].AttachAddRef(csPso.Get());
                                        }
                                    } else {
                                        if (rawCs) rawCs->Release();
                                        const HRESULT effLhr = FAILED(lhr) ? lhr : E_FAIL;
                                        zeroParseAbortLayout = Hex64(mi->layout_hash);
                                        LogDriverPsoFailure("cs_fast", "pipeline_lib", effLhr, dev,
                                                            zeroParseAbortLayout);
                                        if (IsDeviceRemovedHr(dev, effLhr)) {
                                            zeroParseAbortHr = effLhr;
                                        }
                                    }
                                }
                                if (zeroParseAbortHr == S_OK && csPso &&
                                    !IsPsoVariantFailed(dev, mi->layout_hash,
                                                        static_cast<uint32_t>(mh::pso_cache::PsoStage::GfxFast),
                                                        gfxAuxHashZ)) {
                                    std::vector<char> gfxBuf = emuBaseStream;
                                    if (psGfxPtr && psGfxLen) {
                                        D3D12_SHADER_BYTECODE psBc{};
                                        psBc.pShaderBytecode = psGfxPtr;
                                        psBc.BytecodeLength = psGfxLen;
                                        AppendSubobj(gfxBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
                                    }
                                    D3D12_SHADER_BYTECODE vsBc{};
                                    vsBc.pShaderBytecode = fastVs->data();
                                    vsBc.BytecodeLength = fastVs->size();
                                    AppendSubobj(gfxBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vsBc);
                                    AppendSubobj(gfxBuf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                                                 D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
                                    const std::wstring gkey = mh::pipeline_lib::MakePipelineKey(
                                        mi->layout_hash,
                                        static_cast<uint32_t>(mh::pso_cache::PsoStage::GfxFast),
                                        mi->bundle_crc32, gfxAuxHashZ);
                                    const D3D12_PIPELINE_STATE_STREAM_DESC ld =
                                        MakeStreamDesc(gfxBuf, gfxBuf.size());
                                    ID3D12PipelineState* rawGfx = nullptr;
                                    const HRESULT ghr =
                                        lib->LoadPipeline(gkey.c_str(), &ld, IID_PPV_ARGS(&rawGfx));
                                    if (SUCCEEDED(ghr) && rawGfx) {
                                        gfxPso.Attach(rawGfx);
                                    } else {
                                        if (rawGfx) rawGfx->Release();
                                        const HRESULT effGhr = FAILED(ghr) ? ghr : E_FAIL;
                                        zeroParseAbortLayout = Hex64(mi->layout_hash);
                                        LogDriverPsoFailure("gfx_fast", "pipeline_lib", effGhr, dev,
                                                            zeroParseAbortLayout);
                                        LogDriverPsoFailureDetail("gfx_fast", mi->layout_hash, gfxBuf, psGfxLen,
                                                                  origRsFlags, gfxRsFlags, dev, gfxAuxHashZ);
                                        if (IsDeviceRemovedHr(dev, effGhr)) {
                                            zeroParseAbortHr = effGhr;
                                        }
                                    }
                                    if (zeroParseAbortHr == S_OK && tier0Blob &&
                                        !IsPsoVariantFailed(dev, mi->layout_hash,
                                                            static_cast<uint32_t>(mh::pso_cache::PsoStage::GfxTier0),
                                                            gfxAuxHashZ)) {
                                        std::vector<char> t0Buf = emuBaseStream;
                                        if (psGfxPtr && psGfxLen) {
                                            D3D12_SHADER_BYTECODE psBc{};
                                            psBc.pShaderBytecode = psGfxPtr;
                                            psBc.BytecodeLength = psGfxLen;
                                            AppendSubobj(t0Buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
                                        }
                                        D3D12_SHADER_BYTECODE t0VsBc{};
                                        t0VsBc.pShaderBytecode = tier0Blob->data();
                                        t0VsBc.BytecodeLength = tier0Blob->size();
                                        AppendSubobj(t0Buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, t0VsBc);
                                        AppendSubobj(t0Buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                                                     D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
                                        const std::wstring t0key = mh::pipeline_lib::MakePipelineKey(
                                            mi->layout_hash,
                                            static_cast<uint32_t>(mh::pso_cache::PsoStage::GfxTier0),
                                            mi->bundle_crc32, gfxAuxHashZ);
                                        const D3D12_PIPELINE_STATE_STREAM_DESC t0ld =
                                            MakeStreamDesc(t0Buf, t0Buf.size());
                                        ID3D12PipelineState* rawT0 = nullptr;
                                        const HRESULT t0hr =
                                            lib->LoadPipeline(t0key.c_str(), &t0ld, IID_PPV_ARGS(&rawT0));
                                        if (SUCCEEDED(t0hr) && rawT0) {
                                            tier0Pso.Attach(rawT0);
                                        } else {
                                            if (rawT0) rawT0->Release();
                                            const HRESULT effT0hr = FAILED(t0hr) ? t0hr : E_FAIL;
                                            zeroParseAbortLayout = Hex64(mi->layout_hash);
                                            LogDriverPsoFailure("gfx_tier0", "pipeline_lib", effT0hr, dev,
                                                                zeroParseAbortLayout);
                                            if (IsDeviceRemovedHr(dev, effT0hr)) {
                                                zeroParseAbortHr = effT0hr;
                                            } else if (Tier0Enabled()) {
                                                // Non-fatal fallback: compile from blob only if Tier-0 is requested.
                                                HRESULT t0CreateHr = E_FAIL;
                                                std::vector<uint8_t> psVec;
                                                if (psGfxPtr && psGfxLen) psVec.assign(psGfxPtr, psGfxPtr + psGfxLen);
                                                tier0Pso.Attach(CreateGfxPso(
                                                    dev, emuBaseStream, psVec, *tier0Blob, t0CreateHr, ops,
                                                    mi->layout_hash, mi->bundle_crc32,
                                                    mh::pso_cache::PsoStage::GfxTier0, gfxAuxHashZ, true,
                                                    false, origRsFlags, gfxRsFlags));
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        if (csPso && gfxPso) {
                            auto emu = std::make_shared<EmuPso>();
                            emu->layoutHash = mi->layout_hash;
                            emu->layoutHashHex = Hex64(mi->layout_hash);
                            emu->meshGroupId = mi->mesh_group_id;
                            emu->msHash64 = mi->ms_hash64;
                            emu->psHash64 = mi->ps_hash64;
                            emu->asHash64 = mi->as_hash64;
                            emu->rootSigHash64 = rootSigHash64;
                            emu->rootSigHashHex = rootSigHex;
                            emu->hasEntry = true;
                            emu->classification = registry::MregClassification::STATIC_FAST_PATH;
                            emu->useFastPath = true;
                            emu->rejected = false;
                            emu->hasAs = false;
                            emu->isLine = false;
                            emu->autoFast = false;
                            emu->entryIndexSize = mi->entry_index_size;
                            emu->entryUviSize = mi->entry_uvi_size;
                            emu->rsInfo = rsInfo;
                            emu->gameRs = gameRs;
                            emu->gfxRs = gfxVariantRs;
                            emu->computeRs = computeVariantRs;
                            emu->emuUav = emuUav;
                            emu->emuSrv = emuSrv;
                            emu->emuArgsGfx = emuArgsGfx;
                            emu->emuArgsCompute = emuArgsCompute;
                            emu->emuOffGfx = emuOffGfx;
                            emu->emuOffCompute = emuOffCompute;
                            emu->offIsCbv = offIsCbv;
                            emu->gfxParamMap = gfxMapCopy();
                            emu->computeParamMap = computeMapCopy();
                            emu->gfxCbvShrink = gfxShrinkCopy();
                            emu->fast.available = true;
                            emu->fast.cs = std::move(csPso);
                            emu->fast.gfx = std::move(gfxPso);
                            emu->fast.maxPrims = mi->fast_max_prims;
                            emu->fast.maxGroups = mi->fast_max_groups;
                            emu->fast.idxRegion = mi->fast_idx_region;
                            emu->fast.compacted = mi->HasFlag(mh::meta_index::entry_flags::kFastCompacted);
                            emu->fast.indexR16 = mi->HasFlag(mh::meta_index::entry_flags::kFastIndexR16);
                            emu->fast.indexSize = emu->fast.indexR16 ? 2u : 4u;
                            emu->fast.flags = mh::dxil::kVariantFlagAvailable | mh::dxil::kVariantFlagIndexOnly |
                                              (emu->fast.compacted ? mh::dxil::kVariantFlagCompacted : 0u) |
                                              (emu->fast.indexR16 ? mh::dxil::kVariantFlagIndexR16 : 0u);
                            if (TopoCacheEnabled()) {
                                RegisterMsDxbcForTopo(mi->ms_hash64, msPtr, msLen);
                            }
                            if (tier0Pso) {
                                emu->tier0.available = true;
                                emu->tier0.maxPrims = mi->fast_max_prims;
                                emu->tier0.gfx = std::move(tier0Pso);
                            }
                            if (mi->HasFlag(mh::meta_index::entry_flags::kFallbackAvailable)) {
                                auto df = std::make_shared<DeferredFallback>();
                                df->dev = dev;
                                df->dev->AddRef();
                                df->computeRs = computeVariantRs;
                                df->computeRs->AddRef();
                                df->baseStream = emuBaseStream;
                                if (psGfxPtr && psGfxLen) df->psBytes.assign(psGfxPtr, psGfxPtr + psGfxLen);
                                df->layoutHash = mi->layout_hash;
                                df->layoutHashHex = emu->layoutHashHex;
                                df->rootSigHashHex = rootSigHex;
                                df->meshGroupId = mi->mesh_group_id;
                                df->hasMgid = mi->mesh_group_id != 0u;
                                df->bundleCrc = mi->bundle_crc32;
                                df->maxVerts = mi->fb_max_verts;
                                df->maxPrims = mi->fb_max_prims;
                                df->maxGroups = mi->fb_max_groups;
                                df->idxRegion = mi->fb_idx_region;
                                df->vertexBytes = mi->fb_vertex_bytes;
                                df->packedAttr = mi->HasFlag(mh::meta_index::entry_flags::kFallbackPackedAttr);
                                df->gfxAuxHash = gfxAuxHashZ;
                                df->podGfxStreamSafe = true;
                                df->lazyLoadFromDisk = true;
                                df->isLine = false;
                                df->origRsFlags = origRsFlags;
                                df->gfxRsFlags = gfxRsFlags;
                                df->cacheRoot = cacheRootSnapshot;
                                emu->deferredFallback = std::move(df);
                            }
                            RetainEmuPso(emu);
                            void* standInPtr = AcquireStandinHandle(emu, dev, emu->computeRs, emu->gfxRs, true,
                                                                    false, fastCs, ops);
                            if (!standInPtr) {
                                const HRESULT ab = AbortIfDeviceRemoved(E_FAIL);
                                if (FAILED(ab)) return ab;
                                QueueFailure(std::string(), std::string(), std::string(),
                                             static_cast<int32_t>(E_FAIL), "CreatePipelineState(stand_in)",
                                             emu->layoutHashHex, rootSigHex,
                                             BuildPsoFailureFlags(0u, true), true,
                                             mi->mesh_group_id, mi->mesh_group_id != 0u, "stand_in_failed");
                                track::OnPsoCreated(nullptr, desc, E_FAIL);
                                return E_FAIL;
                            }
                            *out = standInPtr;
                            standInCreated = true;
                            {
                                ID3D12PipelineState* qPso = nullptr;
                                if (SUCCEEDED(static_cast<IUnknown*>(standInPtr)
                                                  ->QueryInterface(IID_PPV_ARGS(&qPso))) &&
                                    qPso) {
                                    if (static_cast<void*>(qPso) != standInPtr)
                                        RegisterPsoPointer(static_cast<void*>(qPso), emu);
                                    qPso->Release();
                                }
                            }
                            Diag("info", "emu: pipeline_lib hit stage=cs_fast layout=" + emu->layoutHashHex +
                                             (csFromRamDedup ? " ram_dedup=1" : ""));
                            Diag("info", "emu: pipeline_lib hit stage=gfx_fast layout=" + emu->layoutHashHex);
                            Diag("info", "emu: meta_index hit layout=" + emu->layoutHashHex);
                            track::OnPsoCreated(standInPtr, desc, S_OK);
                            if (prof) {
                                const double ptEnd = QpcNowMs();
                                char pb[192];
                                std::snprintf(pb, sizeof pb,
                                              "emu: profile_pso layout=%s path=zero_parse total_ms=%.3f",
                                              emu->layoutHashHex.c_str(), ptEnd - pt0);
                                Diag("info", pb);
                                std::fprintf(stderr, "[profile] %s\n", pb);
                            }
                            return S_OK;
                        }
                    }
                }
            }
        }

        if (FAILED(zeroParseAbortHr)) {
            QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(zeroParseAbortHr),
                         "CreatePipelineState(pipeline_lib)", zeroParseAbortLayout, rootSigHex, 0u, false, 0u,
                         false, "device_removed");
            track::OnPsoCreated(nullptr, desc, zeroParseAbortHr);
            return zeroParseAbortHr;
        }

        const std::string msHex = mh::Sha256Hex(msPtr, msLen);
        const uint64_t msHash64 = mh::Sha256First8Le(msPtr, msLen);
        std::string psHex;
        uint64_t psHash64 = 0;
        std::vector<uint8_t> psRaw;
        if (psPtr) {
            psRaw.assign(psPtr, psPtr + psLen);
            psHex = mh::Sha256Hex(psRaw.data(), psRaw.size());
            psHash64 = mh::Sha256First8Le(psRaw.data(), psRaw.size());
        }
        std::string asHex;
        uint64_t asHash64 = 0;
        std::vector<uint8_t> asRaw;
        if (asPtr) {
            asRaw.assign(asPtr, asPtr + asLen);
            asHex = mh::Sha256Hex(asRaw.data(), asRaw.size());
            asHash64 = mh::Sha256First8Le(asRaw.data(), asRaw.size());
        }
        const double ptHash = prof ? QpcNowMs() : 0.0;

        const registry::RegistryTable* reg = registry::GlobalRegistry();

        // Metadata del MS: ruta rapida Hito 6.1 desde chunk PSV0/SFI0 sin cargar
        // dxcompiler.dll cuando el bundle ya existe en cache o en el registro;
        // si no, desensamblado completo DXC (con cache en RAM por msHash).
        MsMeta meta;
        std::string metaErr;
        bool metaOk = false;
        const bool sfiNeedsLower16 = ShaderNeedsNative16(msPtr, ms->BytecodeLength);
        if (ExtractMsMetaFromDxbc(msPtr, ms->BytecodeLength, meta)) {
            const uint64_t candLayout = mh::dxil::ComputeLayoutHash(
                registry::kConvertAbiCurrent, msHash64, psHash64, asHash64, rootSigHash64,
                meta.numthreadsX, meta.numthreadsY, meta.numthreadsZ, meta.shaderMaxVerts,
                meta.shaderMaxPrims, meta.outputTopology, meta.needsLower16);
            if ((reg && reg->Resolve(candLayout).found) || CachedBundleExists(cacheRootSnapshot, candLayout)) {
                metaOk = true;
            }
        }
        if (!metaOk) {
            metaOk = ExtractMsMeta(msPtr, ms->BytecodeLength, meta, &metaErr);
        }
        if (!metaOk) {
            Diag("warn", "emu: metadata MS no parseada (" + metaErr + "); se usara FALLBACK");
        }
        // M9: misma fuente que el conversor (tipos half/i16 reales sin debug o
        // flag de baja precision 0x20) cuando la metadata se pudo parsear;
        // fallback a SFI0 0x40000 si no. Se registra discrepancia SFI0/disasm.
        const bool msNeedsLower16 = metaOk ? meta.needsLower16 : sfiNeedsLower16;
        if (metaOk && meta.needsLower16 != sfiNeedsLower16 && g_needsLower16MismatchLog.Allow()) {
            Diag("warn", std::string("emu: needs_lower16 discrepancia SFI0=") +
                             (sfiNeedsLower16 ? "1" : "0") + " disasm=" + (meta.needsLower16 ? "1" : "0") +
                             "; layout usa disasm (conversor)");
        }

        const double ptMeta = prof ? QpcNowMs() : 0.0;

        // layout_hash canonico (con valores 0 si la metadata no se pudo parsear).
        const uint64_t layoutHash = mh::dxil::ComputeLayoutHash(
            registry::kConvertAbiCurrent, msHash64, psHash64, asHash64, rootSigHash64, meta.numthreadsX,
            meta.numthreadsY, meta.numthreadsZ, meta.shaderMaxVerts, meta.shaderMaxPrims,
            metaOk ? meta.outputTopology : static_cast<uint16_t>(3), msNeedsLower16);
        const std::string layoutHex = Hex64(layoutHash);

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
            // Rust v0.10.2: mismatch no es fatal ni escribe pso_failed; FALLBACK
            // cubre la discrepancia. Solo diagnostico.
            Diag("warn", "emu: metadata MS no coincide con registro layout=" + layoutHex +
                             " (no fatal; se degrada a FALLBACK)");
        }

        // 1) El PSO visible para el juego se selecciona al final, cuando ya
        // existen todas las variantes (v0.10.2: PSO real del driver por defecto).
        const bool isLine = metaOk && meta.outputTopology == 2u;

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
        emu->hasAs = hasAs;
        emu->isLine = isLine;
        if (TopoCacheEnabled() && !hasAs && !isLine) {
            RegisterMsDxbcForTopo(msHash64, msPtr, msLen);
        }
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
        emu->emuArgsGfx = emuArgsGfx;
        emu->emuArgsCompute = emuArgsCompute;
        emu->emuOffGfx = emuOffGfx;
        emu->emuOffCompute = emuOffCompute;
        emu->offIsCbv = offIsCbv;
        emu->gfxParamMap = gfxMapCopy();
        emu->computeParamMap = computeMapCopy();
        emu->gfxCbvShrink = gfxShrinkCopy();

        if (!rsReady || !gfxVariantRs || !computeVariantRs || emuUav < 0 || emuSrv < 0 || emuArgsGfx < 0 ||
            emuArgsCompute < 0 || emuOffGfx < 0 || emuOffCompute < 0) {
            emu->buildNote = "root_signature_not_rewritten";
            // Rust v0.10.2: no escribe failure JSON; se sigue al fallback real
            // del stream (null_vs con la root signature original del juego).
            Diag("warn", "emu: root signature sin variantes emu layout=" + layoutHex +
                             " (no fatal; PSO real via stream fallback)");
        }

        // 2) Conversion DXIL (sincronica, cacheada en cache/translated).
        // C5: allow_fast=true siempre que el MS sea convertible a FAST (sin AS,
        // metadata/topologia validas) para que el bundle de cache incluya ambas
        // variantes aunque aun no exista registro; la DECISION de usar FAST en
        // DispatchMesh sigue exigiendo entrada validada + artifact_crc32.
        const bool allowFastConv = metaOk && !hasAs && meta.outputTopology == 3;
        const bool fastCandidate = allowFastConv && rsReady && !metaMismatch && entry != nullptr && res.found &&
                                   res.useFastPath && !res.rejected;
        // Hito 6 (Objetivo 2): auto-FAST permitido por defecto SOLO cuando el
        // registro no tiene entrada (reasonMask exactamente kReasonNotFound y
        // found=false) y la inspeccion estatica es segura. Una entrada explicita
        // FULL_COMPUTE_FALLBACK/REJECTED/UNKNOWN o invalida (CRC/dominio) NO
        // promociona automaticamente; MESH_HYBRID_AUTO_FAST=0 lo desactiva.
        const bool autoFastEligible =
            AutoFastEnabled() && !res.found && res.reasonMask == registry::kReasonNotFound && allowFastConv &&
            rsReady && !metaMismatch && metaOk && !hasAs && meta.outputTopology == 3 && !res.rejected;
        emu->autoFast = false;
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
        req.output_topology = metaOk ? meta.outputTopology : 3u;
        req.needs_lower16 = true;
        req.allow_fast = allowFastConv;
        req.force_fallback = !allowFastConv;  // solo si FAST es imposible (parseo/AS/topologia)
        req.trust_asset_finite = trustAssetFinite;
        req.packed_attr = PackedAttrEnabled();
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
        const double ptConv = prof ? QpcNowMs() : 0.0;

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
                             " auto_fast=" + (autoFastEligible ? "1" : "0") +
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
            f.fastFlags = conv.meta.fast.flags;
            f.fastNanFreeFast = (conv.meta.fast.flags & mh::dxil::kVariantFlagNanFreeFast) != 0u;
            f.fastNanSanitized = (conv.meta.fast.flags & mh::dxil::kVariantFlagNanSanitized) != 0u;
            f.trustAssetFinite = trustAssetFinite;

            // Hito 10 (v0.10.2, paridad Rust): PS nulo (depth-only) o FAST sin
            // NAN_SANITIZED/no disponible => no se intenta auto-FAST; se degrada
            // limpiamente a FALLBACK sin pso_failed. Rechazos de validacion son
            // diagnostico, nunca fallo de PSO.
            const bool fastAvailable = (conv.meta.fast.flags & mh::dxil::kVariantFlagAvailable) != 0;
            const bool fastNanSan = (conv.meta.fast.flags & mh::dxil::kVariantFlagNanSanitized) != 0;
            const VariantValidationPlan vplan =
                PlanVariantValidation(psPtr != nullptr, res.found, autoFastEligible, fastAvailable, fastNanSan);
            if (vplan.validateFast) {
                const FastReject frej = ValidateFastVariant(f);
                fastValid = (frej == FastReject::kNone) && !hasAs && !emu->rejected;
                if (fastCandidate && frej != FastReject::kNone) {
                    Diag("warn", std::string("emu: CreatePipelineState(fast_validation) rechazado reason=") +
                                     FastRejectName(frej) + " layout=" + layoutHex +
                                     " (no fatal; se continua sin FAST)");
                }
            } else if (vplan.validateAutoFast) {
                // Grupo ausente: validacion pura auto-FAST sin fingir entrada de
                // registro. Cualquier rechazo se registra solo en Diag y se
                // mantiene FALLBACK (Rust v0.10.2 no escribe failure JSON).
                const FastReject frej = ValidateAutoFastVariant(f);
                fastValid = (frej == FastReject::kNone) && !hasAs && !emu->rejected;
                if (frej != FastReject::kNone) {
                    Diag("warn", std::string("emu: CreatePipelineState(auto_fast_validation) rechazado reason=") +
                                     FastRejectName(frej) + " layout=" + layoutHex +
                                     " (no fatal; se usa FALLBACK)");
                }
            } else {
                fastValid = false;
                if (autoFastEligible && !res.found) {
                    const char* why = (psPtr == nullptr)
                                          ? "ps_null_depth_only"
                                          : (!fastAvailable ? "fast_not_available" : "fast_nan_sanitized_missing");
                    Diag("info", std::string("emu: auto-FAST omitido reason=") + why + " layout=" + layoutHex +
                                     " (se usa FALLBACK)");
                }
            }
            emu->autoFast = autoFastEligible && vplan.validateAutoFast && fastValid;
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
            fb.fallbackFlags = conv.meta.fallback.flags;
            fb.fallbackIndexR16 = (conv.meta.fallback.flags & mh::dxil::kVariantFlagIndexR16) != 0u;
            fb.fallbackCompacted = (conv.meta.fallback.flags & mh::dxil::kVariantFlagCompacted) != 0u;
            fb.fallbackDrawArgsOffset = conv.meta.fallback.draw_args_offset;
            fb.fallbackTrashOffset = conv.meta.fallback.trash_offset;
            const FastReject brej = ValidateFallbackVariant(fb);
            fallbackValid = (brej == FastReject::kNone);
            if (brej != FastReject::kNone) {
                Diag("warn", std::string("emu: CreatePipelineState(fallback_validation) rechazado reason=") +
                                 FastRejectName(brej) + " layout=" + layoutHex +
                                 " (no fatal; se intenta stream fallback)");
            }
            if (conv.meta.fallback.flags & mh::dxil::kVariantFlagNanSanitized) {
                Diag("info", "emu: NaN sanitization activa layout=" + layoutHex);
            }
        }

        // 4) Crear PSOs emulados (CS + gfx) por variante.
        std::vector<uint8_t> psUsed;
        bool psLowered = false;
        bool psLowerFailed = false;
        LowerPsIfNeeded(dev, ps, psUsed, psLowered, psLowerFailed);
        if (psLowered) {
            // el bytecode del PS bajo no cambia layout_hash (calculado sobre el original)
        }
        if (psLowerFailed) {
            // El PS exige Native16 y el dispositivo no lo soporta (lower16 fallo):
            // ningun PSO gfx emulado con ese PS seria valido. Se degrada sin
            // pso_failed al fallback real del stream (null_vs) y S_OK.
            emu->buildNote = "ps_lower16_failed";
            fastValid = false;
            fallbackValid = false;
            emu->autoFast = false;
        }
        // Hotfix v0.10.9 (paridad Rust engine.rs): si el PS se bajo a 16-bit se
        // sanitiza el bytecode bajo; si no, se reutiliza el sanitizado temprano.
        std::shared_ptr<const std::vector<uint8_t>> psSanitizedFinal;
        if (!psLowerFailed) {
            if (psLowered) {
                psSanitizedFinal = SanitizePsForDevice(static_cast<ID3D12Device*>(dev), psUsed);
            } else {
                psSanitizedFinal = psSanitizedEarly;
            }
        }
        const bool psSanitizedApplied = psSanitizedFinal != nullptr;
        const std::vector<uint8_t>& psEffective =
            psSanitizedApplied ? *psSanitizedFinal : psUsed;
        // Hito 6.1: persistir gfx_state.bin (solo subobjetos POD sin punteros)
        // para que mesh_warmer.exe reproduzca el stream grafico exacto y emita
        // blobs CachedPSO validos para GfxFast/GfxFallback.
        if (conv.ok && !conv.bundle_dir.empty() && podGfxStreamSafe && !podBaseStream.empty()) {
            WriteGfxStateSidecarIfMissing(conv.bundle_dir, podBaseStream);
        }
        // gfx_aux_hash usa el PS efectivo (sanitizado) + mix SANITIZED_PS_AUX_MIX
        // si la PS fue sanitizada (no colisiona con blobs de la PS original).
        const uint64_t gfxAuxHash =
            podGfxStreamSafe
                ? MixGfxAuxHash(
                      mh::pso_cache::ComputeGfxAuxHash(
                          podBaseStream.data(), podBaseStream.size(),
                          psEffective.empty() ? nullptr : psEffective.data(), psEffective.size()),
                      psSanitizedApplied)
                : 0ull;
        // Clave de cache/pso_cache.bin: bundle_crc32 del conversor (fallback a
        // artifact_crc32 si fuese 0). CS usa aux_hash=0; GFX usa gfxAuxHash.
        const uint32_t psoBundleCrc = conv.meta.bundle_crc32 != 0u ? conv.meta.bundle_crc32 : conv.artifact_crc32;
        const double ptPrePso = prof ? QpcNowMs() : 0.0;
        double dtCsFast = 0.0, dtGfxFast = 0.0, dtFb = 0.0;

        if (fastValid && rsReady && !emu->rejected) {
            const double tCs0 = prof ? QpcNowMs() : 0.0;
            HRESULT hrCs = E_FAIL;
            ComPtr<ID3D12PipelineState> cs;
            cs.Attach(CreateCsPso(dev, computeVariantRs, conv.fast_cs, hrCs, ops, layoutHash, psoBundleCrc,
                                  mh::pso_cache::PsoStage::CsFast, 0));
            if (prof) dtCsFast = QpcNowMs() - tCs0;
            if (!cs) {
                const HRESULT ab = AbortIfDeviceRemoved(hrCs);
                if (FAILED(ab)) {
                    Diag("warn", "emu: device removed en CreatePipelineState(emu_cs_fast); se aborta layout=" +
                                     layoutHex);
                    return ab;
                }
                char hrb[24];
                std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hrCs)));
                Diag("warn", std::string("emu: CreatePipelineState(emu_cs_fast) hr=") + hrb +
                                 " reason=emu_cs_fast_failed layout=" + layoutHex +
                                 " (no fatal; se continua sin FAST)");
                fastValid = false;
                emu->autoFast = false;
            } else {
                const double tGfx0 = prof ? QpcNowMs() : 0.0;
                HRESULT hrGfx = E_FAIL;
                ComPtr<ID3D12PipelineState> gfx;
                gfx.Attach(CreateGfxPso(dev, emuBaseStream, psEffective, conv.fast_vs, hrGfx, ops,
                                        layoutHash, psoBundleCrc, mh::pso_cache::PsoStage::GfxFast,
                                        gfxAuxHash, podGfxStreamSafe, false, origRsFlags, gfxRsFlags));
                if (prof) dtGfxFast = QpcNowMs() - tGfx0;
                if (!gfx) {
                    const HRESULT ab = AbortIfDeviceRemoved(hrGfx);
                    if (FAILED(ab)) {
                        Diag("warn", "emu: device removed en CreatePipelineState(emu_gfx_fast); se aborta layout=" +
                                         layoutHex);
                        return ab;
                    }
                    char hrb[24];
                    std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hrGfx)));
                    Diag("warn", std::string("emu: CreatePipelineState(emu_gfx_fast) hr=") + hrb +
                                 " reason=emu_gfx_fast_failed layout=" + layoutHex +
                                 " ps_bytes=" + std::to_string(psEffective.size()) +
                                 " ps_lowered=" + (psLowered ? "1" : "0") +
                                 " (no fatal; se continua sin FAST)");
                    fastValid = false;
                    emu->autoFast = false;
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
                    emu->fast.flags = conv.meta.fast.flags;
                    emu->fast.nanFree = (conv.meta.fast.flags & mh::dxil::kVariantFlagNanFreeFast) != 0u;
                    emu->fast.available = true;
                    // Hito 8B (Tier-0): PSO Direct Pull-VS (no-fatal; FAST sigue disponible).
                    if (!hasAs && !emu->isLine && !conv.tier0_vs.empty() && Tier0Enabled()) {
                        HRESULT hrT0 = E_FAIL;
                        ComPtr<ID3D12PipelineState> t0Gfx;
                        t0Gfx.Attach(CreateGfxPso(dev, emuBaseStream, psEffective, conv.tier0_vs, hrT0, ops,
                                                  layoutHash, psoBundleCrc, mh::pso_cache::PsoStage::GfxTier0,
                                                  gfxAuxHash, podGfxStreamSafe, false, origRsFlags, gfxRsFlags));
                        if (!t0Gfx) {
                            const HRESULT ab = AbortIfDeviceRemoved(hrT0);
                            if (FAILED(ab)) return ab;
                        }
                        if (t0Gfx) {
                            emu->tier0.available = true;
                            emu->tier0.maxPrims = conv.meta.fast.max_prims;
                            emu->tier0.gfx = std::move(t0Gfx);
                        }
                    }
                }
            }
        }
        if (fallbackValid && rsReady && !emu->rejected && hasAs) {
            if (conv.as_cs.empty()) {
                QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(E_FAIL),
                             "CreatePipelineState(emu_as_cs)", layoutHex, rootSigHex,
                             BuildPsoFailureFlags(emu->entryFlags, true), true,
                             mgid, hasMgid, "as_cs_empty");
                fallbackValid = false;
            } else {
                HRESULT hrAs = E_FAIL;
                ComPtr<ID3D12PipelineState> asPso;
                asPso.Attach(CreateCsPso(dev, computeVariantRs, conv.as_cs, hrAs, ops, layoutHash, psoBundleCrc,
                                         mh::pso_cache::PsoStage::AsCs, 0));
                if (!asPso) {
                    const HRESULT ab = AbortIfDeviceRemoved(hrAs);
                    if (FAILED(ab)) return ab;
                    QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(hrAs),
                                 "CreatePipelineState(emu_as_cs)", layoutHex, rootSigHex,
                                 BuildPsoFailureFlags(emu->entryFlags, true), true,
                                 mgid, hasMgid, "emu_as_cs_failed");
                    DumpFailed(asHex, "as", asRaw.data(), asRaw.size());
                    DumpFailed(mh::Sha256Hex(conv.as_cs.data(), conv.as_cs.size()), "as_cs",
                               conv.as_cs.data(), conv.as_cs.size());
                    fallbackValid = false;
                } else {
                    emu->asCsPso = std::move(asPso);
                    emu->asPayloadBytes = conv.meta.reserved[2];
                }
            }
        }
        if (fallbackValid && rsReady && !emu->rejected) {
            const double tFb0 = prof ? QpcNowMs() : 0.0;
            if (emu->fast.available && !emu->rejected) {
                // Hito 6: FAST ya listo; FALLBACK se crea de forma perezosa solo
                // si un dispatch/indirect lo necesita (degradacion o evidencia).
                auto df = std::make_shared<DeferredFallback>();
                df->dev = dev;
                if (df->dev) df->dev->AddRef();
                df->computeRs = computeVariantRs;
                if (df->computeRs) df->computeRs->AddRef();
                df->gameRs = gameRs;
                if (df->gameRs) df->gameRs->AddRef();
                df->baseStream = emuBaseStream;
                df->psBytes = psEffective;
                df->csBytes = conv.fallback_cs;
                df->vsBytes = conv.fallback_vs;
                df->msBytes.assign(msPtr, msPtr + ms->BytecodeLength);
                df->msHashHex = msHex;
                df->psHashHex = psHex;
                df->asHashHex = asHex;
                df->layoutHashHex = layoutHex;
                df->rootSigHashHex = rootSigHex;
                df->entryFlags = emu->entryFlags;
                df->meshGroupId = mgid;
                df->hasMgid = hasMgid;
                df->layoutHash = layoutHash;
                df->bundleCrc = psoBundleCrc;
                df->maxVerts = conv.meta.fallback.max_verts;
                df->maxPrims = conv.meta.fallback.max_prims;
                df->maxGroups = conv.meta.fallback.max_groups;
                df->idxRegion = conv.meta.fallback.idx_region;
                df->vertexBytes = conv.meta.fallback.vertex_bytes;
                df->variantFlags = conv.meta.fallback.flags;
                df->packedAttr = (conv.meta.fallback.flags & mh::dxil::kVariantFlagPackedAttr) != 0u;
                df->gfxAuxHash = gfxAuxHash;
                df->podGfxStreamSafe = podGfxStreamSafe;
                df->origRsFlags = origRsFlags;
                df->gfxRsFlags = gfxRsFlags;
                emu->deferredFallback = std::move(df);
            } else {
                HRESULT hrCs = E_FAIL;
                ComPtr<ID3D12PipelineState> cs;
                cs.Attach(CreateCsPso(dev, computeVariantRs, conv.fallback_cs, hrCs, ops, layoutHash, psoBundleCrc,
                                      mh::pso_cache::PsoStage::CsFallback, 0));
                if (!cs) {
                    const HRESULT ab = AbortIfDeviceRemoved(hrCs);
                    if (FAILED(ab)) {
                        Diag("warn", "emu: device removed en CreatePipelineState(emu_cs_fallback); se aborta layout=" +
                                         layoutHex);
                        return ab;
                    }
                    char hrb[24];
                    std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hrCs)));
                    Diag("warn", std::string("emu: CreatePipelineState(emu_cs_fallback) hr=") + hrb +
                                     " reason=emu_cs_fallback_failed layout=" + layoutHex +
                                     " (no fatal; se usara stream fallback)");
                    fallbackValid = false;
                } else {
                    HRESULT hrGfx = E_FAIL;
                    ComPtr<ID3D12PipelineState> gfx;
                    gfx.Attach(CreateGfxPso(dev, emuBaseStream, psEffective, conv.fallback_vs, hrGfx, ops,
                                            layoutHash, psoBundleCrc, mh::pso_cache::PsoStage::GfxFallback,
                                            gfxAuxHash, podGfxStreamSafe, emu->isLine, origRsFlags, gfxRsFlags));
                    if (!gfx) {
                        const HRESULT ab = AbortIfDeviceRemoved(hrGfx);
                        if (FAILED(ab)) {
                            Diag("warn", "emu: device removed en CreatePipelineState(emu_gfx_fallback); se aborta "
                                         "layout=" + layoutHex);
                            return ab;
                        }
                        char hrb[24];
                        std::snprintf(hrb, sizeof hrb, "0x%08x",
                                      static_cast<unsigned>(static_cast<uint32_t>(hrGfx)));
                        Diag("warn", std::string("emu: CreatePipelineState(emu_gfx_fallback) hr=") + hrb +
                                         " reason=emu_gfx_fallback_failed layout=" + layoutHex +
                                         " ps_bytes=" + std::to_string(psEffective.size()) +
                                         " ps_lowered=" + (psLowered ? "1" : "0") +
                                         " (no fatal; se usara stream fallback)");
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
                        emu->fallback.flags = conv.meta.fallback.flags;
                        emu->fallback.nanFree = false;
                        emu->fallback.available = true;
                    }
                }
            }
            if (prof) dtFb = QpcNowMs() - tFb0;
        }

        if (!emu->fast.available && !emu->fallback.available && emu->buildNote.empty()) {
            emu->buildNote = emu->rejected ? "rejected" : (!conv.ok ? "convert_failed" : "psos_not_ready");
            if (emu->rejected || res.rejected) {
                // Rust v0.10.2: rechazo de registro no escribe failure JSON; el
                // PSO sigue siendo S_OK via handle real del driver.
                Diag("info", "emu: PSO rechazado por registro layout=" + layoutHex +
                                 " (no fatal; handle real via fallback)");
            }
        }

        // 5) Seleccionar el PSO visible real del driver (v0.10.2, paridad Rust)
        // y registrar su puntero -> EmuPso en O(1). Ownership retenida hasta
        // el final del proceso (C4).
        RetainEmuPso(emu);
        const std::vector<uint8_t>* dummyHint =
            !conv.fast_cs.empty() ? &conv.fast_cs : (!conv.fallback_cs.empty() ? &conv.fallback_cs : nullptr);
        const double tStand0 = prof ? QpcNowMs() : 0.0;
        void* acquired = nullptr;
        HRESULT streamFallbackHr = E_FAIL;
        bool streamFallbackAttempted = false;
        if (riidSupported) {
            // Si no hay ninguna variante emulada (p.ej. PS rechazado por el
            // driver o lower16 fallido), preferir el PSO real null_vs del
            // stream (Bloque 1) antes que un dummy compute PSO: es un PSO
            // grafico valido con la root signature original del juego.
            const bool haveVariant = emu->fast.gfx || emu->fast.cs || emu->fallback.gfx || emu->fallback.cs ||
                                     emu->asCsPso || emu->tier0.gfx;
            if (ChooseStandinSelectionMode(haveVariant) == StandinSelectionMode::kStreamFallbackFirst) {
                streamFallbackAttempted = true;
                streamFallbackHr = TryCreateStreamFallback(emu, dev, baseStream, riid, out, emu->isLine, ops);
                if (SUCCEEDED(streamFallbackHr) && out && *out) acquired = *out;
            }
            if (!acquired) {
                acquired = AcquireStandinHandle(emu, dev, computeVariantRs, gfxVariantRs, riidSupported, emu->isLine,
                                                dummyHint, ops);
            }
        }
        HRESULT hrStand = S_OK;
        if (acquired) {
            *out = acquired;
        } else {
            if (!streamFallbackAttempted) {
                hrStand = TryCreateStreamFallback(emu, dev, baseStream, riid, out, emu->isLine, ops);
            } else {
                hrStand = streamFallbackHr;
            }
            if (FAILED(hrStand) || !*out) {
                QueueFailure(msHex, psHex, asHex, static_cast<int32_t>(hrStand), "CreatePipelineState(stand_in)",
                             layoutHex, rootSigHex,
                             BuildPsoFailureFlags(entry ? entry->classify.flags : 0u, true),
                             true, mgid, hasMgid, "stand_in_failed");
                track::OnPsoCreated(nullptr, desc, hrStand);
                return hrStand;
            }
            acquired = *out;
        }
        standInCreated = true;
        const double ptStandIn = prof ? QpcNowMs() : 0.0;
        void* gamePso = acquired;
        {
            ID3D12PipelineState* qPso = nullptr;
            if (SUCCEEDED(static_cast<IUnknown*>(gamePso)->QueryInterface(IID_PPV_ARGS(&qPso))) && qPso) {
                if (static_cast<void*>(qPso) != gamePso) RegisterPsoPointer(static_cast<void*>(qPso), emu);
                qPso->Release();
            }
        }
        Diag("info", "emu: mesh PSO ms=" + msHex.substr(0, 16) + " layout=" + layoutHex +
                         " fast=" + (emu->fast.available ? "1" : "0") +
                         " fallback=" + (emu->fallback.available ? "1" : "0") +
                         " fallback_deferred=" + (emu->deferredFallback ? "1" : "0") +
                         " auto_fast=" + (emu->autoFast ? "1" : "0") +
                         " ps_lowered=" + (psLowered ? "1" : "0") +
                         " ps_lower_failed=" + (psLowerFailed ? "1" : "0") +
                         " nan_free=" + (emu->fast.available && emu->fast.nanFree ? "1" : "0") +
                         " fast_flags=" + Hex32(emu->fast.available ? emu->fast.flags : 0u) +
                         (emu->buildNote.empty() ? std::string() : " note=" + emu->buildNote));
        track::OnPsoCreated(gamePso, desc, hrStand);
        if (prof) {
            const double ptEnd = QpcNowMs();
            char pb[320];
            std::snprintf(
                pb, sizeof pb,
                "emu: profile_pso layout=%s from_cache=%d total_ms=%.3f hash_ms=%.3f meta_ms=%.3f "
                "standin_ms=%.3f rs_ms=%.3f conv_ms=%.3f val_ps_ms=%.3f cs_fast_ms=%.3f "
                "gfx_fast_ms=%.3f fb_ms=%.3f reg_ms=%.3f",
                layoutHex.c_str(), conv.from_cache ? 1 : 0, ptEnd - pt0, ptHash - pt0, ptMeta - ptHash,
                ptStandIn - tStand0, 0.0, ptConv - ptMeta, ptPrePso - ptConv, dtCsFast, dtGfxFast, dtFb,
                ptEnd - ptStandIn);
            Diag("info", pb);
            std::fprintf(stderr, "[profile] %s\n", pb);
        }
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
    if (FAILED(hr)) {
        LogDriverPsoFailure("create_pipeline_state", "live", hr, static_cast<ID3D12Device*>(dev), std::string());
    }
    void* pso = (SUCCEEDED(hr) && out) ? *out : nullptr;
    track::OnPsoCreated(pso, desc, hr);
    return hr;
#endif
}

void RegisterCommandSignature(void* sig, const D3D12_COMMAND_SIGNATURE_DESC* desc, ID3D12RootSignature* rootSig,
                              bool mesh) noexcept {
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
        info.rootSig = static_cast<const void*>(rootSig);
        if (desc) {
            const UINT n = desc->NumArgumentDescs;
            if (desc->pArgumentDescs && n > 0 && n <= 64) {
                std::vector<IndirectArgDescInput> inputs;
                inputs.reserve(n);
                for (UINT i = 0; i < n && desc->pArgumentDescs; ++i) {
                    const D3D12_INDIRECT_ARGUMENT_DESC& d = desc->pArgumentDescs[i];
                    IndirectArgDescInput in;
                    in.type = static_cast<uint32_t>(d.Type);
                    switch (d.Type) {
                    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                        in.rootParamIndex = d.Constant.RootParameterIndex;
                        in.destOffsetDwords = d.Constant.DestOffsetIn32BitValues;
                        in.numDwords = d.Constant.Num32BitValuesToSet;
                        break;
                    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                        in.rootParamIndex = d.ConstantBufferView.RootParameterIndex;
                        break;
                    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                        in.rootParamIndex = d.ShaderResourceView.RootParameterIndex;
                        break;
                    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                        in.rootParamIndex = d.UnorderedAccessView.RootParameterIndex;
                        break;
                    default: break;
                    }
                    inputs.push_back(in);
                }
                info.layout = AnalyzeCommandSignature(inputs.empty() ? nullptr : inputs.data(),
                                                      static_cast<uint32_t>(inputs.size()), desc->ByteStride);
            } else {
                info.layout.reason = "invalid_desc";
            }
        } else {
            info.layout.reason = "null_desc";
        }
        std::unique_lock<std::shared_mutex> lk(g_sigMu);
        if (!g_meshSigs.count(sig) && g_meshSigs.size() >= 4096) g_meshSigs.clear();
        g_meshSigs[sig] = std::move(info);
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

bool GetMeshCommandSignatureInfo(const void* sig, CommandSignatureLayout* layout, const void** rootSig) noexcept {
    if (!sig) return false;
    try {
        std::shared_lock<std::shared_mutex> lk(g_sigMu);
        auto it = g_meshSigs.find(sig);
        if (it == g_meshSigs.end()) return false;
        if (layout) *layout = it->second.layout;
        if (rootSig) *rootSig = it->second.rootSig;
        return true;
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// Recursos por dispositivo
// ---------------------------------------------------------------------------
// Hotfix v0.10.9 (Bloque 2): el scratch debe crearse en K_SCRATCH_READ (contrato
// Rust). Con Debug Layer de Agility 1.618 los buffers ignoran InitialState y
// emiten el aviso benigno 1328 (CREATERESOURCE_STATE_IGNORED) al crearse. Se
// silencia SOLO ese ID de forma transitoria (push/pop de storage filter) durante
// la creacion del scratch, sin alterar el resto de avisos del InfoQueue.
struct ScratchInfoQueueGuard {
    ID3D12InfoQueue* iq = nullptr;
    explicit ScratchInfoQueueGuard(ID3D12Device* dev) noexcept {
        if (!dev) return;
        try {
            ID3D12InfoQueue* q = nullptr;
            if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(&q))) &&
                q) {
                D3D12_MESSAGE_ID denyIds[] = {D3D12_MESSAGE_ID_CREATERESOURCE_STATE_IGNORED};
                D3D12_INFO_QUEUE_FILTER f{};
                f.DenyList.NumIDs = 1;
                f.DenyList.pIDList = denyIds;
                if (SUCCEEDED(q->PushStorageFilter(&f))) {
                    iq = q;
                } else {
                    q->Release();
                }
            }
        } catch (...) {
        }
    }
    ~ScratchInfoQueueGuard() {
        if (!iq) return;
        try {
            (void)iq->PopStorageFilter();
        } catch (...) {
        }
        iq->Release();
        iq = nullptr;
    }
    ScratchInfoQueueGuard(const ScratchInfoQueueGuard&) = delete;
    ScratchInfoQueueGuard& operator=(const ScratchInfoQueueGuard&) = delete;
};

struct DedicatedVramInfo {
    bool known = false;
    uint64_t bytes = 0;
};

DedicatedVramInfo QueryDedicatedVram(ID3D12Device* dev) noexcept {
    DedicatedVramInfo out{};
    if (!dev) return out;
    try {
        IDXGIDevice* dxgiDev = nullptr;
        if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) ||
            !dxgiDev) {
            return out;
        }
        IDXGIAdapter* adapter = nullptr;
        const HRESULT ahr = dxgiDev->GetAdapter(&adapter);
        dxgiDev->Release();
        if (FAILED(ahr) || !adapter) return out;
        DXGI_ADAPTER_DESC desc{};
        const HRESULT dhr = adapter->GetDesc(&desc);
        adapter->Release();
        if (FAILED(dhr)) return out;
        out.known = true;
        out.bytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
    } catch (...) {
    }
    return out;
}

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
    const DedicatedVramInfo vram = QueryDedicatedVram(dev);
    const uint32_t poolMb = EffectiveScratchPoolMb(vram.known, vram.bytes);
    uint64_t scratchTotal = 0ull;
    std::vector<uint32_t> candidates = ScratchPoolCandidatesMb(poolMb);
    if (candidates.empty()) candidates.push_back(kScratchPoolMbMin);
    {
        ScratchInfoQueueGuard iqGuard(dev);
        for (const uint32_t candMb : candidates) {
            const uint64_t sz = ScratchPoolTotalBytes(candMb);
            if (sz < kScratchTotal) continue;
            ID3D12Resource* cand = nullptr;
            hr = ops.createBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, sz,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kScratchRead, &cand);
            if (SUCCEEDED(hr) && cand) {
                rawScratch = cand;
                scratchTotal = sz;
                break;
            }
            if (cand) cand->Release();
            hr = E_OUTOFMEMORY;
        }
    }
    d->scratch.Attach(rawScratch);
    d->scratchRingSlots = kScratchFusionBatchCap;
    d->scratchTotalBytes = scratchTotal;
    if (FAILED(hr) || !d->scratch) {
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(scratch)",
                     std::string(), std::string(), 0, false, 0, false, "scratch_create_failed", false);
        return nullptr;
    }
    d->scratch->SetName(L"mesh_hybrid scratch");
    d->scratchVA = d->scratch->GetGPUVirtualAddress();
    {
        d->scratchBaseMax = ScratchPoolBaseMax(scratchTotal);
        d->scratchFallbackStart = 0ull;
        d->scratchFastSlotCount = ScratchPoolFastSlotCount(scratchTotal);
        d->scratchOwners.clear();
        d->scratchFastScanHint = 0;
        d->scratchAsOwnerCount = 0;
        d->scratchLegacyFallbackOwnerCount = 0;
        d->scratchSubmittedOwners = 0;
        for (uint64_t& w : d->scratchFastUsed) w = 0ull;
    }
    // Hotfix v0.10.8 (Bloque 2): upload ring multi-bloque. El primer bloque
    // (4096 slots x 256 B) se crea aqui; los siguientes bajo demanda hasta 32.
    {
        std::wstring failReason;
        if (!CreateUploadBlock(*d, ops, 0, &failReason)) {
            d->scratch.Reset();
            QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(E_FAIL),
                         "EmuInit(upload)", std::string(), std::string(), 0, false, 0, false,
                         failReason == L"upload_map_failed" ? "upload_map_failed" : "upload_create_failed", false);
            return nullptr;
        }
    }
    // M1: fence propia por dispositivo para saber que slots del upload ring
    // ya consumio la GPU antes de reutilizarlos.
    ID3D12Fence* rawFence = nullptr;
    hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rawFence));
    d->fence.Attach(rawFence);
    if (FAILED(hr) || !d->fence) {
        d->fence.Reset();
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(fence)",
                     std::string(), std::string(), 0, false, 0, false, "fence_create_failed", false);
        return nullptr;
    }
    // Hito 10 (v0.10.1): fence propia del TopologyCache. Best-effort: si falla
    // se deja nula y EnsureTopoCompactor falla cerrado (sin tumbar la init).
    {
        ID3D12Fence* rawTopoFence = nullptr;
        const HRESULT thr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rawTopoFence));
        if (SUCCEEDED(thr) && rawTopoFence) {
            d->topoFence.Attach(rawTopoFence);
        } else {
            if (rawTopoFence) rawTopoFence->Release();
            d->topoFence.Reset();
            Diag("warn", "emu: CreateFence(topo) fallo; TopologyCache compactor deshabilitado fail-safe");
        }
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
        d->topoFence.Reset();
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
        d->topoFence.Reset();
        d->scratch.Reset();
        QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(draw_sig)",
                     std::string(), std::string(), 0, false, 0, false, "draw_sig_create_failed", false);
        return nullptr;
    }
    // M1/v0.10.12: buffer de ceros (512 B upload) para CopyBufferRegion de 4 B
    // al contador indirecto compacted y CBV cero en modo compact; a +256 lleva
    // el marcador [0,0,0,1,0,0] para el offset CBV FAST en ExecuteIndirect.
    {
        ID3D12Resource* rawZero = nullptr;
        hr = ops.createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, 512ull, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, &rawZero);
        d->zeroBlob.Attach(rawZero);
        bool zeroOk = false;
        if (SUCCEEDED(hr) && d->zeroBlob) {
            d->zeroBlob->SetName(L"mesh_hybrid zero4");
            D3D12_RANGE noneRange{0, 0};
            void* zmap = nullptr;
            hr = d->zeroBlob->Map(0, &noneRange, &zmap);
            if (SUCCEEDED(hr) && zmap) {
                std::memset(zmap, 0, 512);
                uint32_t* words = static_cast<uint32_t*>(zmap);
                words[64 + 0] = 0u;
                words[64 + 1] = 0u;
                words[64 + 2] = 0u;
                words[64 + 3] = 1u;
                words[64 + 4] = 0u;
                words[64 + 5] = 0u;
                D3D12_RANGE wroteRange{0, 512};
                d->zeroBlob->Unmap(0, &wroteRange);
                d->zeroVA = d->zeroBlob->GetGPUVirtualAddress();
                d->indirectMarkerVA = d->zeroVA != 0 ? d->zeroVA + 256ull : 0ull;
                zeroOk = true;
            }
        }
        if (!zeroOk) {
            d->zeroBlob.Reset();
            d->drawIndexedSig.Reset();
            d->dispatchSig.Reset();
            d->fence.Reset();
            d->topoFence.Reset();
            d->scratch.Reset();
            QueueFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(hr), "EmuInit(zero_blob)",
                         std::string(), std::string(), 0, false, 0, false, "zero_blob_create_failed", false);
            return nullptr;
        }
    }
    // Hito 7 Fase 3: buffer de 256 B para dispatch indirecto AS -> MS.
    {
        ID3D12Resource* rawAsArg = nullptr;
        HRESULT ahr = ops.createBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, 256ull, D3D12_RESOURCE_FLAG_NONE,
                                       D3D12_RESOURCE_STATE_COMMON, &rawAsArg);
        if (SUCCEEDED(ahr) && rawAsArg) {
            rawAsArg->SetName(L"mesh_hybrid as_dispatch_args");
            d->asDispatchArgBuf.Attach(rawAsArg);
            d->asDispatchArgState = D3D12_RESOURCE_STATE_COMMON;
        }
    }
    const size_t totalSlots = d->uploadBlocks.size() * kUploadSlotsPerBlock;
    d->slotPending.assign(totalSlots, 0ull);
    d->slotReservaId.assign(totalSlots, 0ull);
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

// Hotfix v0.10.8 (paridad Rust v0.10.8 on_device_destroyed): libera los
// valores retenidos del TopologyCache (no deben sobrevivir al device) y limpia
// el estado per-device de capacidades. Se llama desde el hook Release del
// device cuando el refcount llega a 0.
void OnDeviceDestroyed(ID3D12Device* dev) noexcept {
    try {
        track::ClearAllClTopoAccounting();
    } catch (...) {
    }
    if (!dev) return;
    try {
        {
            std::lock_guard<std::mutex> lk(g_capsMu);
            g_native16.erase(static_cast<void*>(dev));
            g_barycentrics.erase(static_cast<void*>(dev));
        }
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (d) {
            std::lock_guard<AdaptiveMutex> rl(d->recordMu);
            d->topoCache.ClearPendingRelease();
        }
    } catch (...) {
    }
}

void FlushPendingDispatchesLocked(ID3D12GraphicsCommandList* cl, track::ClState& s, EmuDevice& d,
                                  const EmuClOps& ops) noexcept {
    if (s.pendingDispatches.empty()) {
        track::SetHasPendingDispatches(s, false);
        return;
    }
    if (!ops.resourceBarrier || !ops.setPipelineState || !ops.setComputeRootSignature ||
        !ops.setGraphicsRootSignature || !ops.setComputeRootUnorderedAccessView ||
        !ops.setComputeRootShaderResourceView || !ops.setComputeRoot32BitConstants ||
        !ops.setGraphicsRootShaderResourceView || !ops.setGraphicsRoot32BitConstants ||
        !ops.iasetIndexBuffer || !ops.iasetPrimitiveTopology || !ops.dispatch ||
        !ops.drawIndexedInstanced || !ops.executeIndirect) {
        s.clearPendingDispatches();
        return;
    }
    ID3D12Resource* scratchRes = d.scratch.Get();
    if (!scratchRes) {
        s.clearPendingDispatches();
        return;
    }
    ID3D12CommandSignature* drawSig = d.drawIndexedSig.Get();

    std::vector<track::ClState::PendingDispatch> batch;
    batch.swap(s.pendingDispatches);
    s.pendingAllocs.clear();
    s.pendingLastStateVer = 0;
    s.emuScratchSlotReuseCursor = 0;
    s.emuPendingHasNonfastAlloc = false;
    track::SetHasPendingDispatches(s, false);

    bool anyOffCbv = false;
    for (const auto& it : batch) {
        if (it.offIsCbv) {
            anyOffCbv = true;
            break;
        }
    }
    if (anyOffCbv && (!ops.setComputeRootConstantBufferView || !ops.setGraphicsRootConstantBufferView)) {
        batch.clear();
        s.pendingDispatches.swap(batch);
        return;
    }
    bool anyGfxShrink = false;
    for (const auto& it : batch) {
        if (it.gfxCbvShrink && !it.gfxCbvShrink->empty()) {
            anyGfxShrink = true;
            break;
        }
    }
    if (anyGfxShrink && !ops.setGraphicsRootConstantBufferView) {
        batch.clear();
        s.pendingDispatches.swap(batch);
        return;
    }

    // Hotfix v0.10.6 (paridad Rust v0.10.7): la emulacion va a mutar estado
    // compute y graphics del driver.
    track::SetEmuActive(s, true);
    s.compute_state_dirty = true;
    s.graphics_state_dirty = true;
    // Delta-binding: conservar las caches solo si la emision previa sigue
    // valida para el estado actual de la CL (paridad Rust args_still_valid_pre).
    const bool argsStillValidPre = s.emuActive && s.emuBoundGfxRs != nullptr && s.emuBoundArgsVer == s.stateVer;
    if (!argsStillValidPre) {
        s.emuBoundGfxArgs.clear();
        s.emuBoundCmpArgs.clear();
    }

    bool uniformBs = true;
    for (size_t i = 1; i < batch.size(); ++i) {
        if (batch[i].hasGfxArgsOverride) {
            uniformBs = false;
            break;
        }
    }
    std::vector<size_t> activeBs;
    if (!uniformBs) {
        activeBs.reserve(batch.size());
        size_t cur = 0;
        for (size_t i = 0; i < batch.size(); ++i) {
            if (batch[i].hasGfxArgsOverride) cur = i;
            activeBs.push_back(cur);
        }
    }

    bool anyGameUav = false;
    for (const auto& it : batch) {
        if (it.hasGameUav) {
            anyGameUav = true;
            break;
        }
    }
    auto keyOf = [](const track::ClState::PendingDispatch& it) noexcept -> std::pair<uint64_t, uintptr_t> {
        return {it.meshGroupId != 0u ? it.meshGroupId : it.layoutHash,
                reinterpret_cast<uintptr_t>(it.csPso)};
    };
    bool mixedKeys = false;
    if (!anyGameUav && batch.size() > 1u) {
        const auto firstKey = keyOf(batch[0]);
        for (size_t i = 1; i < batch.size(); ++i) {
            if (keyOf(batch[i]) != firstKey) {
                mixedKeys = true;
                break;
            }
        }
    }
    std::vector<size_t> csOrder;
    if (mixedKeys) {
        std::vector<std::pair<uint64_t, uintptr_t>> csKeys;
        csKeys.reserve(batch.size());
        for (const auto& it : batch) csKeys.push_back(keyOf(it));
        csOrder = PlanCsEmissionOrder(csKeys, false);
    }

    // 1. Una sola barrera hacia UNORDERED_ACCESS antes del lote de compute.
    // Hotfix v0.10.9 (Bloque 2): estado de scratch POR CL; cada secuencia
    // empieza en kEmuScratchRead (o el estado que dejo la fase previa de esta
    // misma CL).
    if (s.emuScratchState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        const D3D12_RESOURCE_BARRIER tb =
            MakeTransition(scratchRes, s.emuScratchState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ops.resourceBarrier(cl, 1, &tb);
        s.emuScratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    } else {
        const D3D12_RESOURCE_BARRIER ub = MakeUavBarrier(scratchRes);
        ops.resourceBarrier(cl, 1, &ub);
    }

    // Hito 9: profiling GPU opt-in (4 timestamps por muestra, cero coste off).
    ProfSampleRef prof{};
    const bool profOn = BeginProfSample(d, ops, prof);
    if (profOn) EmitProfTimestamp(ops, cl, prof, 0u);

    // 2. Fase Compute: CS_1 .. CS_N
    const bool emuWasFlushed = s.emuActive && s.emuBoundGfxRs != nullptr;
    const bool argsStillValid = emuWasFlushed && s.emuBoundArgsVer == s.stateVer;
    void* boundCmpRs = emuWasFlushed ? s.emuBoundComputeRs : nullptr;
    void* boundCmpPso = nullptr;
    uint64_t boundCmpArgsVer = argsStillValid ? s.emuBoundArgsVer : 0u;
    bool boundCmpOffValid = false;
    UINT boundCmpOff[6] = {0, 0, 0, 0, 0, 0};
    for (size_t i = 0; i < batch.size(); ++i) {
        const size_t idx = csOrder.empty() ? i : csOrder[i];
        const auto& it = batch[idx];
        if (boundCmpRs != it.computeRs) {
            ops.setComputeRootSignature(cl, static_cast<ID3D12RootSignature*>(it.computeRs));
            s.compute_state_dirty = true;
            TraceRsEvent(cl, "emu_cs_rs", false, it.computeRs);
            boundCmpRs = it.computeRs;
            boundCmpArgsVer = 0u;
            boundCmpOffValid = false;
            s.emuBoundCmpArgs.clear();
        }
        if (boundCmpArgsVer != it.stateVer) {
            const size_t bsIdx = uniformBs ? 0u : activeBs[idx];
            if (batch[bsIdx].hasGfxArgsOverride) {
                BindRootArgsImpl(cl, ops, batch[bsIdx].gfxArgsOverride, false, it.computeParamMap.get(), nullptr,
                                 nullptr, &s.emuBoundCmpArgs);
                boundCmpArgsVer = it.stateVer;
            }
        }
        if (boundCmpPso != it.csPso) {
            ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(it.csPso));
            boundCmpPso = it.csPso;
        }
        ops.setComputeRootUnorderedAccessView(cl, it.emuUav, it.scratchSlotVa);
        ops.setComputeRootShaderResourceView(cl, it.emuArgsCompute, it.dimsVa);
        if (!boundCmpOffValid || boundCmpOff[0] != it.ox || boundCmpOff[1] != it.oy ||
            boundCmpOff[2] != it.oz || boundCmpOff[3] != it.nx || boundCmpOff[4] != it.ny ||
            boundCmpOff[5] != it.nz) {
            const UINT off[6] = {it.ox, it.oy, it.oz, it.nx, it.ny, it.nz};
            (void)BindComputeOffImpl(cl, ops, it.emuOffCompute, off, it.offVa, it.offIsCbv);
            boundCmpOffValid = true;
            std::memcpy(boundCmpOff, off, sizeof(off));
        }
        ops.dispatch(cl, it.nx, it.ny, it.nz);
    }
    s.emuBoundComputeRs = boundCmpRs;

    if (profOn) EmitProfTimestamp(ops, cl, prof, 1u);

    // 3. UNA SOLA barrera UAV -> kScratchRead para todo el lote.
    {
        const D3D12_RESOURCE_BARRIER tbRd =
            MakeTransition(scratchRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kScratchRead);
        ops.resourceBarrier(cl, 1, &tbRd);
        s.emuScratchState = kScratchRead;
    }
    if (profOn) EmitProfTimestamp(ops, cl, prof, 2u);

    // 4. Fase Graphics: VS_1 .. VS_N en orden estricto de envio.
    void* boundGfxRs = emuWasFlushed ? s.emuBoundGfxRs : nullptr;
    void* boundGfxPso = nullptr;
    uint64_t boundGfxArgsVer = argsStillValid ? s.emuBoundArgsVer : 0u;
    bool boundTopoTri = emuWasFlushed && s.emuBoundTopoTri;
    bool boundTopoValid = emuWasFlushed;
    bool boundGfxOffValid = false;
    UINT boundGfxOff[6] = {0, 0, 0, 0, 0, 0};
    uint64_t boundGfxSrvVa = 0u;
    uint64_t boundIbVa = 0u;
    uint32_t boundIbSize = 0u;
    uint32_t boundIbFmt = 0u;

    for (size_t idx = 0; idx < batch.size(); ++idx) {
        const auto& it = batch[idx];
        const bool rsChanged = (boundGfxRs != it.gfxRs);
        if (rsChanged) {
            ops.setGraphicsRootSignature(cl, static_cast<ID3D12RootSignature*>(it.gfxRs));
            s.graphics_state_dirty = true;
            TraceRsEvent(cl, "emu_gfx_rs", true, it.gfxRs);
            boundGfxRs = it.gfxRs;
            boundGfxArgsVer = 0u;
            boundGfxOffValid = false;
            boundGfxSrvVa = 0u;
            s.emuBoundGfxArgs.clear();
        }
        if (boundGfxArgsVer != it.stateVer) {
            const size_t bsIdx = uniformBs ? 0u : activeBs[idx];
            if (batch[bsIdx].hasGfxArgsOverride) {
                BindRootArgsImpl(cl, ops, batch[bsIdx].gfxArgsOverride, true, it.gfxParamMap.get(),
                                 it.gfxCbvShrink.get(), &batch[bsIdx].shrinkCbVas, &s.emuBoundGfxArgs);
                boundGfxArgsVer = it.stateVer;
            }
        }
        if ((!it.indexOnly || rsChanged) && boundGfxSrvVa != it.scratchSlotVa) {
            ops.setGraphicsRootShaderResourceView(cl, it.emuSrv, it.scratchSlotVa);
            boundGfxSrvVa = it.scratchSlotVa;
        }
        if (boundGfxPso != it.gfxPso) {
            ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(it.gfxPso));
            boundGfxPso = it.gfxPso;
        }
        if (it.isLine) {
            if (!boundTopoValid || boundTopoTri) {
                ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_LINELIST);
                boundTopoTri = false;
                boundTopoValid = true;
            }
        } else if (!boundTopoValid || !boundTopoTri) {
            ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            boundTopoTri = true;
            boundTopoValid = true;
        }
        if (boundIbVa != it.scratchSlotVa || boundIbSize != it.idxRegion || boundIbFmt != it.ibFmt) {
            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = it.scratchSlotVa;
            ibv.SizeInBytes = it.idxRegion;
            ibv.Format = static_cast<DXGI_FORMAT>(it.ibFmt);
            ops.iasetIndexBuffer(cl, &ibv);
            boundIbVa = it.scratchSlotVa;
            boundIbSize = it.idxRegion;
            boundIbFmt = it.ibFmt;
        }
        ops.setGraphicsRootShaderResourceView(cl, it.emuArgsGfx, it.dimsVa);
        if (!boundGfxOffValid || boundGfxOff[0] != it.ox || boundGfxOff[1] != it.oy ||
            boundGfxOff[2] != it.oz || boundGfxOff[3] != it.nx || boundGfxOff[4] != it.ny ||
            boundGfxOff[5] != it.nz) {
            const UINT off[6] = {it.ox, it.oy, it.oz, it.nx, it.ny, it.nz};
            (void)BindGraphicsOffImpl(cl, ops, it.emuOffGfx, off, it.offVa, it.offIsCbv);
            boundGfxOffValid = true;
            std::memcpy(boundGfxOff, off, sizeof(off));
        }
        const uint64_t groups = static_cast<uint64_t>(it.nx) * it.ny * it.nz;
        if (it.compacted && drawSig) {
            ops.executeIndirect(cl, drawSig, static_cast<UINT>(groups), scratchRes,
                                it.slotAlloc.baseOffset + kDrawArgsOffset, nullptr, 0);
        } else {
            const uint64_t vpp = it.isLine ? 2ull : 3ull;
            const uint64_t drawCount = groups * it.maxPrims * vpp;
            ops.drawIndexedInstanced(cl, static_cast<UINT>(drawCount), 1, 0, 0, 0);
        }
    }

    s.emuBoundGfxRs = boundGfxRs;
    s.emuBoundArgsVer = boundGfxArgsVer;
    s.emuBoundTopoTri = boundTopoTri;
    s.emuBoundOffValid = boundGfxOffValid;
    std::memcpy(s.emuBoundOff, boundGfxOff, sizeof(boundGfxOff));
    s.emuBoundScratchVA = boundIbVa;
    s.emuBoundIbSize = boundIbSize;
    s.emuBoundIbFmt = boundIbFmt;

    if (profOn && !batch.empty()) {
        const auto& it0 = batch[0];
        FinishProfSample(ops, cl, s, prof, it0.nx, it0.ny, it0.nz, true);
    }

    if (mh::CaptureIsEnabled()) {
        Diag("info", "emu: barrier_fusion flush batch=" + std::to_string(batch.size()) + " barriers=1");
    }
    batch.clear();
    s.pendingDispatches.swap(batch);
}

void FlushPendingDispatches(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept {
    if (!cl || !track::AnyPendingDispatches()) return;
    try {
        auto s = track::FindClState(cl);
        if (!s || s->pendingDispatches.empty()) return;
        EmuDevice* dp = static_cast<EmuDevice*>(s->emuDeviceCached);
        std::shared_ptr<EmuDevice> keep;
        if (!dp) {
            keep = FindEmuDevice(s->emuDevice);
            if (!keep) {
                s->clearPendingDispatches();
                return;
            }
            dp = keep.get();
            s->emuDeviceCached = dp;
        }
        std::lock_guard<AdaptiveMutex> rl(dp->recordMu);
        FlushPendingDispatchesLocked(cl, *s, *dp, ops);
    } catch (...) {
    }
}

void FlushEmuStateIfActive(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept {
    if (!cl || (!track::AnyEmuActive() && !track::AnyPendingDispatches())) return;
    try {
        auto s = track::FindClState(cl);
        if (!s) return;
        if (!s->pendingDispatches.empty()) {
            EmuDevice* dp = static_cast<EmuDevice*>(s->emuDeviceCached);
            std::shared_ptr<EmuDevice> keep;
            if (!dp) {
                keep = FindEmuDevice(s->emuDevice);
                if (keep) {
                    dp = keep.get();
                    s->emuDeviceCached = dp;
                }
            }
            if (dp) {
                std::lock_guard<AdaptiveMutex> rl(dp->recordMu);
                FlushPendingDispatchesLocked(cl, *s, *dp, ops);
            } else {
                s->clearPendingDispatches();
            }
        }
        if (!s->emuActive) return;
        if (!ops.setPipelineState || !ops.setGraphicsRootSignature || !ops.iasetIndexBuffer ||
            !ops.iasetPrimitiveTopology || !ops.setComputeRootSignature) {
            return;
        }
        if (s->pso && !IsEmuPso(s->pso)) ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(s->pso));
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
            ops.setComputeRootSignature(cl, nullptr);
        }
        s->emuDirtyReset();
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------
// Hotfix v0.10.6 (paridad Rust v0.10.7): restauracion/preparacion del estado
// del host cuando la emulacion muto el driver (root signature, bindings, PSO,
// index buffer, topologia). Los hooks llaman a estas funciones antes de
// trackear y reenviar la llamada del host al driver.
// ---------------------------------------------------------------------------
void RestoreHostComputeStateIfDirty(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept {
    if (!cl) return;
    try {
        auto s = track::FindClState(cl);
        if (!s || !s->compute_state_dirty) return;
        if (!ops.setComputeRootSignature) {
            // Sin setter de RS compute no se puede restaurar: dejar el flag
            // dirty para que una llamada posterior con ops completos recupere.
            return;
        }
        if (TraceRootsEnabled()) {
            char detail[224];
            const int n = std::snprintf(
                detail, sizeof detail,
                "cl=0x%llx cmp_rs=0x%llx pso=0x%llx pso_emu=%s gfx_dirty=%d pending=%llu",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cl)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(s->cmp.rs)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(s->pso)),
                IsEmuPso(s->pso) ? "true" : "false", s->graphics_state_dirty ? 1 : 0,
                static_cast<unsigned long long>(s->pendingDispatches.size()));
            if (n > 0 && n < static_cast<int>(sizeof detail)) {
                TraceRootsEvent("restore_compute", std::string(detail, static_cast<size_t>(n)));
            }
        }
        if (ops.setPipelineState && s->pso && !IsEmuPso(s->pso)) {
            ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(s->pso));
        }
        if (s->cmp.rs) {
            ops.setComputeRootSignature(cl, static_cast<ID3D12RootSignature*>(s->cmp.rs));
            BindRootArgsImpl(cl, ops, s->cmp, false);
        } else {
            ops.setComputeRootSignature(cl, nullptr);
        }
        s->compute_state_dirty = false;
        s->emuInvalidateAllBindings();
        if (!s->graphics_state_dirty && !s->compute_state_dirty && s->pendingDispatches.empty()) {
            track::SetEmuActive(*s, false);
        }
    } catch (...) {
    }
}

void RestoreHostGraphicsStateIfDirty(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept {
    if (!cl) return;
    try {
        auto s = track::FindClState(cl);
        if (!s || !s->graphics_state_dirty) return;
        if (!ops.setGraphicsRootSignature || !ops.iasetIndexBuffer || !ops.iasetPrimitiveTopology) return;
        if (TraceRootsEnabled()) {
            char detail[256];
            const int n = std::snprintf(
                detail, sizeof detail,
                "cl=0x%llx gfx_rs=0x%llx pso=0x%llx pso_emu=%s topo=%u has_ib=%d cmp_dirty=%d pending=%llu",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cl)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(s->gfx.rs)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(s->pso)),
                IsEmuPso(s->pso) ? "true" : "false", static_cast<unsigned>(s->topo), s->hasIb ? 1 : 0,
                s->compute_state_dirty ? 1 : 0,
                static_cast<unsigned long long>(s->pendingDispatches.size()));
            if (n > 0 && n < static_cast<int>(sizeof detail)) {
                TraceRootsEvent("restore_graphics", std::string(detail, static_cast<size_t>(n)));
            }
        }
        if (ops.setPipelineState && s->pso && !IsEmuPso(s->pso)) {
            ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(s->pso));
        }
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
        s->graphics_state_dirty = false;
        s->emuInvalidateAllBindings();
        if (!s->graphics_state_dirty && !s->compute_state_dirty && s->pendingDispatches.empty()) {
            track::SetEmuActive(*s, false);
        }
    } catch (...) {
    }
}

void PrepareNewComputeRootSignature(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept {
    if (!cl) return;
    try {
        auto s = track::FindClState(cl);
        if (!s || !s->compute_state_dirty) return;
        if (TraceRootsEnabled()) {
            char detail[224];
            const int n = std::snprintf(
                detail, sizeof detail, "cl=0x%llx pso=0x%llx pso_emu=%s gfx_dirty=%d pending=%llu",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cl)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(s->pso)),
                IsEmuPso(s->pso) ? "true" : "false", s->graphics_state_dirty ? 1 : 0,
                static_cast<unsigned long long>(s->pendingDispatches.size()));
            if (n > 0 && n < static_cast<int>(sizeof detail)) {
                TraceRootsEvent("prepare_new_cs_rs", std::string(detail, static_cast<size_t>(n)));
            }
        }
        if (ops.setPipelineState && s->pso && !IsEmuPso(s->pso)) {
            ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(s->pso));
        }
        s->compute_state_dirty = false;
        s->emuInvalidateAllBindings();
        if (!s->graphics_state_dirty && !s->compute_state_dirty && s->pendingDispatches.empty()) {
            track::SetEmuActive(*s, false);
        }
    } catch (...) {
    }
}

void PrepareNewGraphicsRootSignature(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept {
    if (!cl) return;
    try {
        auto s = track::FindClState(cl);
        if (!s || !s->graphics_state_dirty) return;
        if (!ops.iasetIndexBuffer || !ops.iasetPrimitiveTopology) return;
        if (TraceRootsEnabled()) {
            char detail[256];
            const int n = std::snprintf(
                detail, sizeof detail,
                "cl=0x%llx pso=0x%llx pso_emu=%s topo=%u has_ib=%d cmp_dirty=%d pending=%llu",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cl)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(s->pso)),
                IsEmuPso(s->pso) ? "true" : "false", static_cast<unsigned>(s->topo), s->hasIb ? 1 : 0,
                s->compute_state_dirty ? 1 : 0,
                static_cast<unsigned long long>(s->pendingDispatches.size()));
            if (n > 0 && n < static_cast<int>(sizeof detail)) {
                TraceRootsEvent("prepare_new_gfx_rs", std::string(detail, static_cast<size_t>(n)));
            }
        }
        if (ops.setPipelineState && s->pso && !IsEmuPso(s->pso)) {
            ops.setPipelineState(cl, static_cast<ID3D12PipelineState*>(s->pso));
        }
        if (s->hasIb)
            ops.iasetIndexBuffer(cl, &s->ib);
        else
            ops.iasetIndexBuffer(cl, nullptr);
        ops.iasetPrimitiveTopology(cl, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(s->topo));
        s->graphics_state_dirty = false;
        s->emuInvalidateAllBindings();
        if (!s->graphics_state_dirty && !s->compute_state_dirty && s->pendingDispatches.empty()) {
            track::SetEmuActive(*s, false);
        }
    } catch (...) {
    }
}

static void CleanupEmuClUnsubmitted(void* cl) noexcept {
    try {
        auto s = track::FindClState(cl);
        if (!s) return;
        s->emuDirtyReset();
        s->profSamples.clear();
        s->clearPendingDispatches();
        const bool hasTopoRb = !s->topoRbSlots.empty();
        const bool hasUpload = !s->emuUploadSlots.empty();
        const bool hasScratch = s->emuScratchFastSlot != kScratchNoSlot ||
                                !s->emuScratchFallbackBases.empty() || s->emuScratchAsOwned ||
                                s->emuScratchHasOwner;
        const bool hasTopoKeys = !s->topoCreated.empty() || !s->topoUsed.empty();
        if (hasTopoRb || hasUpload || hasScratch || hasTopoKeys) {
            auto d = FindEmuDevice(s->emuDevice);
            if (d) {
                // R5 fail-safe: si alguna ranura de esta CL sigue reservada
                // (UINT64_MAX) la CL nunca llego a ExecuteCommandLists y sus
                // transiciones grabadas se descartan con el Reset.
                std::lock_guard<AdaptiveMutex> rl(d->recordMu);
                if (ProfileGpuEnabled() && d->fence) {
                    const uint64_t completed = d->fence->GetCompletedValue();
                    const uint64_t freq = d->profiler.freq;
                    d->profiler.harvest(completed, freq);
                }
                if (hasTopoKeys) {
                    // Paridad Rust v0.10.8: una CL que creo entradas del
                    // TopologyCache y se resetea/destruye sin enviar no puede
                    // dejarlas cacheables (otra CL haria hit sobre ib_res no
                    // inicializado). Solo se tocan las instancias exactas (ids).
                    for (const auto& pr : s->topoCreated) {
                        const uint64_t id = pr.second;
                        (void)d->topoCache.ForceRetireId(id);
                        const uint32_t n = s->topoUsedCount(id) > 0u ? s->topoUsedCount(id) : 1u;
                        d->topoCache.CancelPendingUse(id, n);
                    }
                    for (const auto& pr : s->topoUsed) {
                        const uint64_t id = pr.second;
                        if (s->topoCreatedSet.find(id) == s->topoCreatedSet.end()) {
                            const uint32_t n = s->topoUsedCount(id) > 0u ? s->topoUsedCount(id) : 1u;
                            d->topoCache.CancelPendingUse(id, n);
                        }
                    }
                    const uint64_t completedTopo =
                        d->topoFence ? d->topoFence->GetCompletedValue() : 0ull;
                    (void)d->topoCache.DrainReleased(completedTopo);
                }
                if (hasTopoRb) {
                    // Slots de readback del TopologyCache reservados por esta CL
                    // pero no enviados: liberar solo si el token sigue siendo de
                    // esta reserva y no fueron marcados submitted.
                    for (const auto& h : s->topoRbSlots) {
                        (void)d->topoCompactor.rbSlots.DiscardUnsubmitted(h.first, h.second);
                    }
                }
                if (hasScratch) {
                    // Hotfix v0.10.9 (paridad Rust cleanup_emu_cl_unsubmitted):
                    // los owners nunca enviados (fence==0) se liberan de
                    // inmediato; los ya enviados (fence!=0) siguen reservando
                    // sus rangos hasta que completa su fence.
                    ReleaseScratchOwnersUnsubmitted(*d, s->id);
                    DrainScratchOwners(*d);
                }
                if (hasUpload) {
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
                        if (s->emuTouchedNorm) d->normState = d->committedNormState;
                        if (s->emuTouchedDrawRec) d->drawRecState = d->committedDrawRecState;
                        if (g_resyncLog.Allow()) {
                            Diag("info", "emu: Reset de CL con DispatchMesh grabado sin ejecutar; "
                                         "slots_liberados=" + std::to_string(freed));
                        }
                    }
                }
            }
        }
        // Paridad Rust cleanup_emu_cl_unsubmitted: limpia slots del upload ring,
        // scratch por CL (bump de generacion) y contabilidad TopologyCache.
        s->emuUploadReset();
    } catch (...) {
    }
}

void OnClReset(void* cl) noexcept { CleanupEmuClUnsubmitted(cl); }
void OnClDestroyed(void* cl) noexcept { CleanupEmuClUnsubmitted(cl); }

void HandleExecuteCommandLists(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists,
                               PFN_QueueExecuteCommandLists orig) noexcept {
    bool origCalled = false;
    try {
        std::vector<UploadSlotRef> slots;
        std::vector<track::ClState::ProfSample> profSamples;
        std::vector<TopoRbHandle> topoHandles;
        std::vector<std::pair<uint64_t, uint32_t>> topoUses;
        std::vector<std::pair<uint64_t, uint64_t>> scratchCls;
        std::vector<std::shared_ptr<track::ClState>> emuStates;
        std::shared_ptr<EmuDevice> d;
        if (queue && lists && numLists) {
            for (UINT i = 0; i < numLists; ++i) {
                auto s = track::FindClState(lists[i]);
                if (!s) continue;
                const bool hasProf = ProfileGpuEnabled() && !s->profSamples.empty();
                const bool hasTopoRb = !s->topoRbSlots.empty();
                const bool hasTopoKeys = !s->topoUsed.empty() || !s->topoCreated.empty();
                const bool hasScratch = s->emuScratchFastSlot != kScratchNoSlot ||
                                        !s->emuScratchFallbackBases.empty() || s->emuScratchAsOwned ||
                                        s->emuScratchHasOwner;
                if (s->emuUploadSlots.empty() && !hasProf && !hasTopoRb && !hasTopoKeys && !hasScratch)
                    continue;
                if (!d) d = FindEmuDevice(s->emuDevice);
                if (!d || s->emuDevice != d->key) continue;
                slots.insert(slots.end(), s->emuUploadSlots.begin(), s->emuUploadSlots.end());
                if (hasProf) {
                    profSamples.insert(profSamples.end(), s->profSamples.begin(), s->profSamples.end());
                }
                if (hasTopoRb) {
                    topoHandles.reserve(topoHandles.size() + s->topoRbSlots.size());
                    for (const auto& h : s->topoRbSlots) {
                        topoHandles.push_back(TopoRbHandle{h.first, h.second});
                    }
                }
                if (hasTopoKeys) {
                    topoUses.reserve(topoUses.size() + s->topoUsed.size());
                    for (const auto& tr : s->topoUsed) {
                        const uint64_t id = tr.second;
                        const uint32_t cnt = s->topoUsedCount(id) > 0u ? s->topoUsedCount(id) : 1u;
                        topoUses.emplace_back(id, cnt);
                    }
                }
                if (hasScratch) scratchCls.emplace_back(s->id, s->emuScratchGen);
                emuStates.push_back(s);
            }
        }
        // v0.10.10: fail-safe de submission: sella usos/readback contra una
        // fence inalcanzable (u64::MAX) en vez de destruir recursos que la GPU
        // puede estar referenciando. Requiere recordMu tomado.
        auto failTopoSubmissionLocked = [&](EmuDevice& dev) {
            dev.topoCache.SealSubmission(topoUses, ~0ull);
            for (const TopoRbHandle& h : topoHandles) {
                (void)dev.topoCompactor.rbSlots.MarkSubmitted(h.slot, h.token, ~0ull);
            }
            dev.topoFenceQueries.fetch_add(1, std::memory_order_relaxed);
            const uint64_t completed = dev.topoFence ? dev.topoFence->GetCompletedValue() : 0ull;
            (void)dev.topoCache.DrainReleased(completed);
        };
        const bool needTopo = !topoHandles.empty() || !topoUses.empty();
        if (!d || (slots.empty() && profSamples.empty() && topoHandles.empty() && topoUses.empty() &&
                   scratchCls.empty())) {
            if (orig) orig(queue, numLists, lists);
            origCalled = true;
            return;
        }

        // R2/R5: serializa el par ExecuteCommandLists original + Signal por
        // dispositivo/cola para que el fence monotonico corresponda al orden
        // real de ejecucion; si otra cola distinta ejecuta CLs emuladas se
        // degrada a skip (sin compartir scratch/upload ring entre colas).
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
        auto assignSubmissionFenceLocked = [&]() {
            if (disabled) return;
            {
                std::lock_guard<std::mutex> ul(d->uploadMu);
                d->fenceNext = d->fenceNext + 1ull;
                if (d->fenceNext == 0ull) d->fenceNext = 1ull;
                signalValue = d->fenceNext;
                for (const auto& ref : slots) {
                    (void)AssignUploadSlotExecution(ref.slot, ref.reservaId, signalValue, d->slotPending,
                                                    d->slotReservaId);
                }
            }
            willSignal = true;
            if (signalValue != 0ull) {
                d->submittedFence = signalValue;
                uint32_t sealed = 0;
                for (const auto& cg : scratchCls) {
                    for (auto& o : d->scratchOwners) {
                        if (ScratchOwnerShouldSeal(o.ownerCl, o.gen, o.fence, cg.first, cg.second)) {
                            o.fence = signalValue;
                            if (sealed != 0xFFFFFFFFu) ++sealed;
                        }
                    }
                }
                if (d->scratchSubmittedOwners > 0xFFFFFFFFu - sealed) {
                    d->scratchSubmittedOwners = 0xFFFFFFFFu;
                } else {
                    d->scratchSubmittedOwners += sealed;
                }
            }
            for (const auto& s : emuStates) {
                if (s->emuTouchedNorm) d->committedNormState = s->emuNormStateAfter;
                if (s->emuTouchedDrawRec) d->committedDrawRecState = s->emuDrawRecStateAfter;
            }
            if (ProfileGpuEnabled() && !profSamples.empty() && signalValue != 0ull) {
                for (const auto& ps : profSamples) {
                    GpuProfiler::Pending p{};
                    p.slot = ps.slot;
                    p.fv = signalValue;
                    p.nx = ps.nx;
                    p.ny = ps.ny;
                    p.nz = ps.nz;
                    p.fused = ps.fused;
                    d->profiler.pending.push_back(p);
                }
            }
        };

        // Pacing de sumisiones emuladas (MESH_HYBRID_MAX_INFLIGHT): coste 0 por
        // debajo del tope; al alcanzarlo se espera de forma acotada sin retener
        // recordMu durante la espera.
        bool pacingWait = false;
        uint64_t pacingTarget = 0;
        ID3D12Fence* pacingFence = nullptr;
        HANDLE pacingEvent = nullptr;
        if (!disabled) {
            std::lock_guard<AdaptiveMutex> rl(d->recordMu);
            if (d->fence && d->fence.Get()) {
                const uint64_t completed = d->fence->GetCompletedValue();
                const uint64_t fenceNext = d->fenceNext;
                const uint64_t inflight = fenceNext > completed ? fenceNext - completed : 0ull;
                uint64_t prevMax = g_maxObservedInflight.load(std::memory_order_relaxed);
                while (inflight > prevMax &&
                       !g_maxObservedInflight.compare_exchange_weak(prevMax, inflight,
                                                                    std::memory_order_relaxed)) {
                }
                const uint32_t cap = MaxInflightSubmissions();
                const auto target = InflightWaitTarget(fenceNext, completed, cap);
                if (target.has_value()) {
                    g_inflightWaitCount.fetch_add(1, std::memory_order_relaxed);
                    pacingWait = true;
                    pacingTarget = *target;
                    pacingFence = d->fence.Get();
                    pacingEvent = EnsurePacingEvent(*d);
                }
            }
            if (!pacingWait) assignSubmissionFenceLocked();
        }
        if (pacingWait) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(kPacingWaitBudgetMs);
            if (!WaitPacingFence(pacingFence, pacingEvent, pacingTarget, deadline)) {
                LogPacingWarn("emu: pacing MESH_HYBRID_MAX_INFLIGHT wait agotado/fallo target=" +
                              std::to_string(pacingTarget) + "; se continua fail-safe");
            }
            std::lock_guard<AdaptiveMutex> rl(d->recordMu);
            assignSubmissionFenceLocked();
        }
        ID3D12Fence* uploadFence = d->fence ? d->fence.Get() : nullptr;

        origCalled = true;
        if (orig) orig(queue, numLists, lists);
        if (willSignal && uploadFence && signalValue != 0ull) {
            const HRESULT hr = queue ? queue->Signal(uploadFence, signalValue) : E_FAIL;
            if (FAILED(hr) && g_multiQueueLog.Allow()) {
                char hrb[24];
                snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(hr));
                Diag("warn", std::string("emu: Signal de fence de upload fallo hr=") + hrb);
            }
        }
        if (needTopo) {
            const bool failSafe = disabled || !willSignal || !uploadFence || signalValue == 0ull;
            if (failSafe) {
                std::lock_guard<AdaptiveMutex> rl(d->recordMu);
                failTopoSubmissionLocked(*d);
            } else if (d->topoFence && d->topoFence.Get()) {
                ID3D12Fence* tf = d->topoFence.Get();
                uint64_t topoVal = 0;
                {
                    std::lock_guard<AdaptiveMutex> rl(d->recordMu);
                    ++d->topoFenceNext;
                    if (d->topoFenceNext == 0ull) ++d->topoFenceNext;
                    topoVal = d->topoFenceNext;
                }
                const HRESULT thr = queue ? queue->Signal(tf, topoVal) : E_FAIL;
                if (SUCCEEDED(thr)) {
                    std::lock_guard<AdaptiveMutex> rl(d->recordMu);
                    d->topoCache.SealSubmission(topoUses, topoVal);
                    for (const TopoRbHandle& h : topoHandles) {
                        (void)d->topoCompactor.rbSlots.MarkSubmitted(h.slot, h.token, topoVal);
                    }
                    d->topoFenceQueries.fetch_add(1, std::memory_order_relaxed);
                    const uint64_t completed = tf->GetCompletedValue();
                    (void)d->topoCache.DrainReleased(completed);
                } else {
                    if (g_topoSignalFailLog.Allow()) {
                        char hrb[24];
                        snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(thr));
                        Diag("warn", std::string("emu: Signal de fence de TopologyCache fallo hr=") + hrb);
                    }
                    std::lock_guard<AdaptiveMutex> rl(d->recordMu);
                    failTopoSubmissionLocked(*d);
                }
            } else {
                std::lock_guard<AdaptiveMutex> rl(d->recordMu);
                failTopoSubmissionLocked(*d);
            }
            for (auto& st : emuStates) {
                st->clearTopoKeys();
                st->topoRbSlots.clear();
            }
        }
        submitLk.unlock();
        if (willSignal && uploadFence && signalValue != 0ull && ProfileGpuEnabled()) {
            const ULONGLONG deadline = GetTickCount64() + 2000ull;
            uint64_t done = 0;
            for (;;) {
                done = uploadFence->GetCompletedValue();
                if (done >= signalValue || GetTickCount64() >= deadline) break;
                SwitchToThread();
            }
            std::lock_guard<AdaptiveMutex> rl(d->recordMu);
            done = uploadFence->GetCompletedValue();
            uint64_t freq = d->profiler.freq;
            if (freq == 0 && queue) {
                HRESULT hrf = queue->GetTimestampFrequency(&freq);
                if (FAILED(hrf)) freq = 0;
            }
            d->profiler.harvest(done, freq);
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

struct VariantEvalView {
    const mh::track::BindState& gfx;
    const std::vector<RsParamLayout>* rsParams = nullptr;
    bool hasEntry = false;
    uint64_t meshGroupId = 0;
    uint16_t entryIndexSize = 0;
    uint16_t entryUviSize = 0;
    bool autoFast = false;
    bool fastAvail = false;
    bool fallbackAvail = false;
};

static void EvaluateVariantView(const VariantEvalView& v, VariantSelection& out) {
    out = VariantSelection{};
    // Hotfix v0.10.9 (Bloque 3, paridad Rust evaluate_variant_selection):
    // solo evidencia de root constants (b1 space0 en {2,4}) e identidad del PSO;
    // sin DispatchArgPattern/make_dispatch_key ni asignaciones en heap.
    out.validGroupMatch = (v.hasEntry && v.meshGroupId != 0) || v.autoFast;
    if (v.rsParams) {
        const size_t lim = (std::min)(v.rsParams->size(), v.gfx.args.size());
        for (size_t i = 0; i < lim; ++i) {
            const RsParamLayout& p = (*v.rsParams)[i];
            if (p.type == static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) && p.space == 0 &&
                p.shaderRegister == 1 && p.numDwords >= 1) {
                const track::RootArg& a = v.gfx.args[i];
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
    if (out.indexEvidence && v.hasEntry) {
        if (v.entryIndexSize != out.inferredIndexSize || v.entryUviSize != out.inferredIndexSize) {
            out.indexMismatch = true;
        }
    }
    out.choice = ChooseVariantForPso(out.validGroupMatch, out.indexEvidence, out.indexMismatch, v.autoFast,
                                     v.fastAvail, v.fallbackAvail);
}

static VariantEvalView VariantViewForPso(const track::BindState& gfx, const EmuPso& e) noexcept {
    VariantEvalView v{gfx};
    v.rsParams = e.rsInfo ? &e.rsInfo->params : nullptr;
    v.hasEntry = e.hasEntry;
    v.meshGroupId = e.meshGroupId;
    v.entryIndexSize = e.entryIndexSize;
    v.entryUviSize = e.entryUviSize;
    v.autoFast = e.autoFast;
    v.fastAvail = e.fast.available;
    v.fallbackAvail = e.fallback.available;
    return v;
}

// Cache compacta por CL (estado/stateVer/psoGen) sin heap alloc por draw.
static void GetCachedVariantSelectionView(track::ClState& s, const VariantEvalView& v, uint64_t psoGenNow,
                                          bool refresh, VariantSelection& out) {
    if (!refresh && s.emuVariantCacheValid && s.emuVariantStateVer == s.stateVer &&
        s.emuVariantPso == s.pso && s.emuVariantPsoGen == psoGenNow) {
        out.validGroupMatch = s.emuVariantValidGroup;
        out.indexEvidence = s.emuVariantIndexEvidence;
        out.inferredIndexSize = s.emuVariantInferredIndexSize;
        out.indexMismatch = s.emuVariantIndexMismatch;
        out.choice = static_cast<VariantChoice>(s.emuVariantChoice);
        return;
    }
    EvaluateVariantView(v, out);
    s.emuVariantCacheValid = true;
    s.emuVariantStateVer = s.stateVer;
    s.emuVariantPso = s.pso;
    s.emuVariantPsoGen = psoGenNow;
    s.emuVariantValidGroup = out.validGroupMatch;
    s.emuVariantIndexEvidence = out.indexEvidence;
    s.emuVariantInferredIndexSize = out.inferredIndexSize;
    s.emuVariantIndexMismatch = out.indexMismatch;
    s.emuVariantChoice = static_cast<int32_t>(out.choice);
}

static void GetCachedVariantSelection(track::ClState& s, const EmuPso& e, uint64_t psoGenNow, bool refresh,
                                      VariantSelection& out) {
    GetCachedVariantSelectionView(s, VariantViewForPso(s.gfx, e), psoGenNow, refresh, out);
}

// ---------------------------------------------------------------------------
// Hito 9 (Hito 6 Rust): compactor GPU perezoso del TopologyCache
// (cs_count -> cs_scan -> cs_scatter, 3 PSOs compute + RS propio).
// ---------------------------------------------------------------------------
bool BuildCompactEntrySource(const char* entry, std::string& out) {
    const std::string needle = std::string("void ") + entry + "(";
    std::string src(COMPACT_IB_HLSL ? COMPACT_IB_HLSL : "");
    const size_t pos = src.find(needle);
    if (pos == std::string::npos) return false;
    src.replace(pos, needle.size(), "void main(");
    out = std::move(src);
    return true;
}

bool EnsureTopoCompactor(EmuDevice& d, const EmuClOps& ops) {
    if (d.topoCompactor.tried) return d.topoCompactor.ok;
    d.topoCompactor.tried = true;
    if (!d.topoFence) {
        if (g_topoCompactorFailLog.Allow())
            Diag("warn", "emu: topo compactor sin fence propia (topoFence nula); compactacion omitida fail-safe");
        return false;
    }
#if defined(MESH_HYBRID_WITH_DXIL) && defined(MESH_HYBRID_WITH_DXC)
    try {
        if (!d.dev || !ops.createComputePso || !ops.createRootSignature || !ops.createBuffer) {
            if (g_topoCompactorFailLog.Allow())
                Diag("warn", "emu: topo compactor sin ops/dispositivo; compactacion omitida fail-safe");
            return false;
        }
        PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize = nullptr;
        {
            std::shared_lock<std::shared_mutex> lk(g_apiMu);
            serialize = g_serializeVRS;
        }
        if (!serialize) {
            if (g_topoCompactorFailLog.Allow())
                Diag("warn", "emu: topo compactor sin serialize API; compactacion omitida fail-safe");
            return false;
        }
        const char* entryNames[3] = {"cs_count", "cs_scan", "cs_scatter"};
        std::vector<uint8_t> bins[3];
        for (int i = 0; i < 3; ++i) {
            std::string src;
            if (!BuildCompactEntrySource(entryNames[i], src)) {
                if (g_topoCompactorFailLog.Allow())
                    Diag("warn", std::string("emu: topo compactor HLSL sin entrada ") + entryNames[i]);
                return false;
            }
            std::string err;
            const std::int32_t chr = mh::dxil::dxc::CompileHlsl(src, L"cs_6_0", &bins[i], &err);
            if (chr != 0 || bins[i].empty()) {
                char hrb[24];
                std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(chr)));
                if (g_topoCompactorFailLog.Allow())
                    Diag("warn", std::string("emu: topo compactor CompileHlsl(") + entryNames[i] +
                                     ") fallo hr=" + hrb + " " + err);
                return false;
            }
        }
        D3D12_ROOT_PARAMETER1 params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC1 rd{};
        rd.NumParameters = 3;
        rd.pParameters = params;
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        std::vector<uint8_t> rsBlob;
        std::string rsErr;
        if (!SerializeDesc1(serialize, rd, rsBlob, &rsErr)) {
            if (g_topoCompactorFailLog.Allow())
                Diag("warn", "emu: topo compactor root sig serialize fallo: " + rsErr);
            return false;
        }
        ID3D12RootSignature* rawRs = nullptr;
        HRESULT hr = ops.createRootSignature(d.dev.Get(), 0, rsBlob.data(), rsBlob.size(), IID_PPV_ARGS(&rawRs));
        if (FAILED(hr) || !rawRs) {
            if (rawRs) rawRs->Release();
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
            if (g_topoCompactorFailLog.Allow())
                Diag("warn", std::string("emu: topo compactor root sig fallo hr=") + hrb);
            return false;
        }
        d.topoCompactor.rs.Attach(rawRs);
        auto makeCs = [&](const std::vector<uint8_t>& bc, TopoComPtr<ID3D12PipelineState>& out) -> bool {
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = d.topoCompactor.rs.Get();
            cd.CS.pShaderBytecode = bc.data();
            cd.CS.BytecodeLength = bc.size();
            ID3D12PipelineState* rawPso = nullptr;
            const HRESULT phr = ops.createComputePso(d.dev.Get(), &cd, IID_PPV_ARGS(&rawPso));
            if (FAILED(phr) || !rawPso) {
                if (rawPso) rawPso->Release();
                char hrb[24];
                std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(phr)));
                if (g_topoCompactorFailLog.Allow())
                    Diag("warn", std::string("emu: topo compactor PSO rechazado hr=") + hrb);
                return false;
            }
            out.Attach(rawPso);
            return true;
        };
        if (!makeCs(bins[0], d.topoCompactor.psoCount) || !makeCs(bins[1], d.topoCompactor.psoScan) ||
            !makeCs(bins[2], d.topoCompactor.psoScatter)) {
            return false;
        }
        const UINT64 rbBytes = static_cast<UINT64>(COMPACT_MAX_COUNT_SLOTS) * 4ull;
        ID3D12Resource* rawRb = nullptr;
        const HRESULT hrRb = ops.createBuffer(d.dev.Get(), D3D12_HEAP_TYPE_READBACK, rbBytes,
                                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rawRb);
        if (SUCCEEDED(hrRb) && rawRb) {
            TopoComPtr<ID3D12Resource> rb;
            rb.Attach(rawRb);
            void* mapped = nullptr;
            D3D12_RANGE range{0, static_cast<SIZE_T>(rbBytes)};
            const HRESULT hrMap = rb->Map(0, &range, &mapped);
            if (SUCCEEDED(hrMap) && mapped) {
                d.topoCompactor.countRb = std::move(rb);
                d.topoCompactor.countRbPtr = static_cast<const uint32_t*>(mapped);
            }
        } else if (rawRb) {
            rawRb->Release();
        }
        d.topoCompactor.rbSlots.Reset();
        d.topoCompactor.ok = true;
        return true;
    } catch (...) {
        if (g_topoCompactorFailLog.Allow()) Diag("warn", "emu: excepcion en EnsureTopoCompactor");
        return false;
    }
#else
    (void)d;
    (void)ops;
    if (g_topoCompactorFailLog.Allow())
        Diag("warn", "emu: topo compactor sin DXC (MESH_HYBRID_WITH_DXC); compactacion omitida fail-safe");
    return false;
#endif
}

bool HandleDispatchMeshReason(ID3D12GraphicsCommandList6* self, UINT x, UINT y, UINT z, const EmuClOps& ops,
                              const char** outReason) noexcept {
    // Hotfix v0.10.9 (Bloque 3): cache de EmuPso por CL con generacion global,
    // sin busqueda/lock en el mapa de PSOs por draw; seleccion de variante
    // cacheada en ClState (sin heap alloc por draw).
    auto fail = [outReason](const char* why) noexcept -> bool {
        if (outReason) *outReason = why;
        return false;
    };
    if (outReason) *outReason = "none";
    try {
        if (!self) return fail("null_self");
        std::shared_ptr<track::ClState> s = track::GetClState(self);
        if (!s) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoPsoLog.Allow()) Diag("warn", "emu: DispatchMesh sin ClState; draw saltado");
            return fail("cl_missing");
        }
        if (x == 0u || y == 0u || z == 0u) {
            return fail("zero_dispatch_dims");
        }
        const uint64_t psoGenNow = g_emuPsoGen.load(std::memory_order_acquire);
        EmuPso* e = GetCachedEmuPsoForCl(*s);
        if (!e) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoPsoLog.Allow()) Diag("warn", "emu: DispatchMesh sobre PSO no emulado; draw saltado");
            return fail("pso_not_registered");
        }
        if (e->rejected || (!e->fast.available && !e->fallback.available)) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNotReadyLog.Allow())
                Diag("warn", "emu: DispatchMesh emulacion no lista (" +
                                 (e->buildNote.empty() ? std::string("no_variant") : e->buildNote) + "); draw saltado");
            return fail(e->rejected ? "pso_rejected_or_rs_mismatch" : "variant_none");
        }
        if (!ops.resourceBarrier || !ops.setPipelineState || !ops.setComputeRootSignature ||
            !ops.setGraphicsRootSignature || !ops.setComputeRootDescriptorTable ||
            !ops.setGraphicsRootDescriptorTable || !ops.setComputeRoot32BitConstants ||
            !ops.setGraphicsRoot32BitConstants || !ops.setComputeRootConstantBufferView ||
            !ops.setGraphicsRootConstantBufferView || !ops.setComputeRootShaderResourceView ||
            !ops.setGraphicsRootShaderResourceView || !ops.setComputeRootUnorderedAccessView ||
            !ops.setGraphicsRootUnorderedAccessView || !ops.iasetIndexBuffer || !ops.iasetPrimitiveTopology ||
            !ops.dispatch || !ops.drawIndexedInstanced || !ops.executeIndirect || !ops.copyBufferRegion) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNotReadyLog.Allow()) Diag("warn", "emu: EmuClOps incompleto; draw saltado");
            return fail("ops_incomplete");
        }
        if (s->gfx.rs != e->gameRs) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipRsMismatchLog.Allow())
                Diag("warn", "emu: DispatchMesh root signature activa distinta a la del PSO; draw saltado");
            return fail("pso_rejected_or_rs_mismatch");
        }
        if (e->emuUav < 0 || e->emuSrv < 0 || e->emuArgsGfx < 0 || e->emuArgsCompute < 0 || e->emuOffGfx < 0 ||
            e->emuOffCompute < 0 || !e->computeRs || !e->gfxRs) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: indices/root signatures emu invalidos; draw saltado");
            return fail("pso_indices_invalid");
        }
        if (e->offIsCbv && (!ops.setComputeRootConstantBufferView || !ops.setGraphicsRootConstantBufferView)) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: off_is_cbv sin setters CBV; draw saltado");
            return fail("cbv_setters_missing");
        }
        if (e->gfxCbvShrink && !e->gfxCbvShrink->empty() && !ops.setGraphicsRootConstantBufferView) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            return fail("cbv_setters_missing");
        }

        EmuDevice* dp = static_cast<EmuDevice*>(s->emuDeviceCached);
        if (!dp) {
            ID3D12Device* rawDev = nullptr;
            if (FAILED(self->GetDevice(IID_PPV_ARGS(&rawDev))) || !rawDev) {
                if (rawDev) rawDev->Release();
                g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                if (g_skipDeviceLog.Allow()) Diag("warn", "emu: GetDevice fallo en DispatchMesh");
                return fail("device_missing");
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
                return fail("device_missing");
            }
            dp = d.get();
            s->emuDeviceCached = dp;
        }

        // R5: serializa la grabacion emulada por dispositivo y degrada a skip si
        // se detecto mas de una cola directa/ExecuteCommandLists distinta.
        std::unique_lock<AdaptiveMutex> recordLock(dp->recordMu);
        if (dp->multiQueueDisabled.load(std::memory_order_acquire)) {
            WarnMultiQueueOnce(*dp);
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            return fail("multi_queue_disabled");
        }

        VariantSelection sel;
        GetCachedVariantSelection(*s, *e, psoGenNow, false, sel);
        bool validGroupMatch = sel.validGroupMatch;
        bool indexEvidence = sel.indexEvidence;
        uint32_t inferredIndexSize = sel.inferredIndexSize;
        bool indexMismatch = sel.indexMismatch;
        VariantChoice choice = sel.choice;
        // Hito 6: FALLBACK perezoso. Solo si la seleccion actual no es FAST y
        // el FALLBACK aun no existe; en el hot path (FAST o FALLBACK listo) no
        // se anade trabajo.
        if ((choice != VariantChoice::kFast || !e->fast.available) && !e->fallback.available &&
            e->deferredFallback) {
            EmuDeviceOps devOps;
            devOps.createComputePso = ops.createComputePso;
            devOps.createGfxPso = ops.createGfxPso;
            if (EnsureFallbackVariant(*e, devOps)) {
                GetCachedVariantSelection(*s, *e, psoGenNow, true, sel);
                validGroupMatch = sel.validGroupMatch;
                indexEvidence = sel.indexEvidence;
                inferredIndexSize = sel.inferredIndexSize;
                indexMismatch = sel.indexMismatch;
                choice = sel.choice;
            }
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
        } else if (!indexEvidence && !e->autoFast && g_indexEvidenceLog.Allow()) {
            Diag("warn", "emu: sin evidencia de index_size/UVI por-draw (root constants b1[0]); no se promociona FAST");
        }

        // -------------------------------------------------------------------
        // Hito 8B (Tier-0): Direct Pull-VS (DrawInstanced sin compute/scratch/barreras).
        // Solo aplica a DispatchMesh directo; ExecuteIndirect sigue en FAST/FALLBACK.
        // -------------------------------------------------------------------
        if (e->tier0.available && e->tier0.gfx && !e->hasAs && !e->isLine &&
            Tier0Enabled() && ops.drawInstanced && e->tier0.maxPrims > 0u) {
            const uint64_t drawVerts64 = static_cast<uint64_t>(e->tier0.maxPrims) * 3ull;
            if (drawVerts64 > 0ull && drawVerts64 <= 0xFFFFFFFFull) {
                uint32_t tcx = 0, tcy = 0, tcz = 0;
                ComputeChunkDims(x, y, z, kTier0MaxGroups, tcx, tcy, tcz);
                if (tcx > 0 && tcy > 0 && tcz > 0) {
                    const bool offIsCbv = e->offIsCbv;
                    // Hotfix v0.10.9 (auditoria MEDIO): fijar emuDevice antes de
                    // reservar slots del upload ring (off_is_cbv o gfx_cbv_shrink)
                    // para que ExecuteCommandLists/OnClReset liberen la CL.
                    s->emuDevice = dp->key;
                    const size_t slotBase = s->emuUploadSlots.size();
                    bool slotsOk = true;
                    uint64_t tier0Accepted = 0;
                    if (offIsCbv) {
                        const uint64_t fx = (static_cast<uint64_t>(x) + tcx - 1u) / tcx;
                        const uint64_t fy = (static_cast<uint64_t>(y) + tcy - 1u) / tcy;
                        const uint64_t fz = (static_cast<uint64_t>(z) + tcz - 1u) / tcz;
                        uint64_t totalChunks = 0;
                        if (fx != 0 && fy != 0 && fz != 0 && fx <= UINT64_MAX / fy) {
                            const uint64_t fxy = fx * fy;
                            if (fxy <= UINT64_MAX / fz) totalChunks = fxy * fz;
                        }
                        if (totalChunks == 0) {
                            slotsOk = false;
                        } else {
                            {
                                std::lock_guard<std::mutex> ulk(dp->uploadMu);
                                tier0Accepted =
                                    ReserveUploadSlotsLocked(*dp, *s, totalChunks, ops);
                            }
                            if (tier0Accepted == 0) {
                                slotsOk = false;
                            } else if (tier0Accepted < totalChunks && g_uploadFullLog.Allow()) {
                                Diag("warn", "emu: upload ring lleno; chunks=" +
                                                 std::to_string(totalChunks) + " procesados=" +
                                                 std::to_string(tier0Accepted) +
                                                 " (resto omitido, sin corromper slots)");
                            }
                        }
                    }
                    if (slotsOk) {
                        ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(self);
                        ID3D12PipelineState* t0Pso = e->tier0.gfx.Get();
                        bool emitOk = true;
                        size_t tier0ChunkIdx = 0;
                        std::optional<std::vector<std::pair<UINT, uint64_t>>> tier0ShrinkVas;
                        const uint64_t fxT0 = (static_cast<uint64_t>(x) + tcx - 1u) / tcx;
                        const uint64_t fyT0 = (static_cast<uint64_t>(y) + tcy - 1u) / tcy;
                        const uint64_t fzT0 = (static_cast<uint64_t>(z) + tcz - 1u) / tcz;
                        const uint64_t totalT0 =
                            (offIsCbv ? tier0Accepted : fxT0 * fyT0 * fzT0);
                        for (size_t k = 0; k < static_cast<size_t>(totalT0) && emitOk; ++k) {
                                    ChunkCoord cc{};
                                    if (!ChunkCoordsAt(k, x, y, z, tcx, tcy, tcz, &cc)) {
                                        emitOk = false;
                                        break;
                                    }
                                    const UINT ox = cc.ox;
                                    const UINT oy = cc.oy;
                                    const UINT oz = cc.oz;
                                    const UINT nx = cc.nx;
                                    const UINT ny = cc.ny;
                                    const UINT nz = cc.nz;
                                    const uint64_t groups64 = static_cast<uint64_t>(nx) * ny * nz;
                                    if (groups64 == 0ull || groups64 > 0xFFFFFFFFull) {
                                        emitOk = false;
                                        break;
                                    }
                                    if (!s->pendingDispatches.empty()) {
                                        FlushPendingDispatchesLocked(cl, *s, *dp, ops);
                                    }
                                    const bool tier0GfxRsChanged = !s->emuActive || s->emuBoundGfxRs != e->gfxRs;
                                    const bool needRsArgs =
                                        tier0GfxRsChanged || s->emuBoundArgsVer != s->stateVer;
                                    if (needRsArgs && e->gfxCbvShrink && !e->gfxCbvShrink->empty() &&
                                        !tier0ShrinkVas.has_value()) {
                                        const auto vas = UploadShrinkCbPlan(*dp, *s, ops, s->gfx,
                                                                            e->gfxParamMap.get(), *e->gfxCbvShrink);
                                        if (!vas.has_value()) {
                                            emitOk = false;
                                            break;
                                        }
                                        tier0ShrinkVas = std::move(*vas);
                                    }
                                    const UINT off6[6] = {ox, oy, oz, nx, ny, nz};
                                    uint64_t offVa = 0;
                                    if (offIsCbv) {
                                        const uint32_t slotId = s->emuUploadSlots[slotBase + tier0ChunkIdx].slot;
                                        ++tier0ChunkIdx;
                                        UINT* slotDst = UploadSlotPtr(*dp, slotId);
                                        WriteUploadDimsSlot(slotDst, off6, nx, ny, nz);
                                        offVa = UploadSlotVa(*dp, slotId);
                                    }
                                    track::SetEmuActive(*s, true);
                                    // Hotfix v0.10.9 (Bloque 3): Tier-0 pull-VS solo toca
                                    // estado graphics; no usa compute RS/bindings ni CS
                                    // (compute_state_dirty permanece intacto).
                                    s->graphics_state_dirty = true;
                                    if (needRsArgs) {
                                        if (tier0GfxRsChanged) s->emuBoundGfxArgs.clear();
                                        ops.setGraphicsRootSignature(cl, e->gfxRs);
                                        TraceRsEvent(cl, "emu_gfx_rs", true, e->gfxRs);
                                        BindRootArgsImpl(cl, ops, s->gfx, true, e->gfxParamMap.get(),
                                                         e->gfxCbvShrink.get(),
                                                         tier0ShrinkVas.has_value() ? &*tier0ShrinkVas : nullptr,
                                                         &s->emuBoundGfxArgs);
                                        s->emuBoundGfxRs = e->gfxRs;
                                        s->emuBoundArgsVer = s->stateVer;
                                        s->emuBoundOffValid = false;
                                    }
                                    if (!s->emuBoundTopoTri) {
                                        ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                                        s->emuBoundTopoTri = true;
                                    }
                                    ops.setPipelineState(cl, t0Pso);
                                    if (!s->emuBoundOffValid ||
                                        std::memcmp(s->emuBoundOff, off6, sizeof(off6)) != 0) {
                                        (void)BindGraphicsOffImpl(cl, ops, static_cast<UINT>(e->emuOffGfx), off6,
                                                                  offVa, offIsCbv);
                                        s->emuBoundOffValid = true;
                                        std::memcpy(s->emuBoundOff, off6, sizeof(off6));
                                    }
                                    s->emuBoundScratchVA = 0u;
                                    s->emuBoundIbSize = 0u;
                                    s->emuBoundIbFmt = 0u;
                                    ops.drawInstanced(cl, static_cast<UINT>(drawVerts64),
                                                      static_cast<UINT>(groups64), 0u, 0u);
                        }
                        if (!emitOk) return fail("tier0_emit_failed");
                        if (g_dispatchVariantLog.Allow()) {
                            Diag("info", "emu: DispatchMesh emulado variant=TIER0 has_as=0 is_line=0 tier0=1");
                        }
                        return true;
                    }
                }
            }
        }

        // -------------------------------------------------------------------
        // Hito 9 (Hito 6 Rust): Tier-0 Indexed (`TopologyCache`): IB R16_UINT
        // compactado persistente en VRAM. En HIT: cero CS, cero barreras, cero
        // slot del upload ring; DrawIndexedInstanced(live_count) con dirty-track.
        // En MISS (Frame 1): FAST CS (+ compactor de 3 pasos si hay degenerados)
        // hacia un buffer DEFAULT persistente.
        // -------------------------------------------------------------------
        const bool topoFenceReady = EmuDeviceTopoFenceReady(*dp);
        const bool topoVariantEligible =
            TopoCacheEnabled() && choice == VariantChoice::kFast && e->fast.available && !e->hasAs &&
            !e->isLine && !e->fast.compacted && e->fast.indexR16 && e->fast.maxGroups > 0u &&
            e->fast.maxPrims > 0u;
        if (topoVariantEligible && s->enhancedBarriersSeen && g_topoEnhancedBarrierLog.Allow()) {
            Diag("warn", "emu: TopologyCache omitido (enhanced_barriers); fallback a FAST dinamico");
        }
        if (topoVariantEligible && !s->enhancedBarriersSeen && !topoFenceReady && g_topoNoFenceLog.Allow()) {
            Diag("warn", "emu: TopologyCache omitido (sin fence dedicada topoFence); fallback a FAST dinamico");
        }
        const bool directTopoRoute = topoVariantEligible && !s->enhancedBarriersSeen && topoFenceReady;
        if (directTopoRoute && s->topoAutoBypass) {
            const uint64_t psoKey = e->meshGroupId != 0u ? e->meshGroupId : e->layoutHash;
            if (dp->topoCache.TopoDynamicShouldSkip(psoKey)) NoteTopoDynamicSkip();
            else NoteTopoClBypassSkip();
        }
        if (directTopoRoute && !s->topoAutoBypass) {
            bool lowHitBlocked = false;
            bool depsResolved = false;
            {
                std::lock_guard<std::mutex> tlk(e->topoMu);
                if (!e->topoDeps.has_value()) {
                    const bool allowAnalysis =
                        e->topoAnalysisSuppressed
                            ? dp->topoCache.LowHitProbeDispatch()
                            : (TopoAnalysisIsCached(e->msHash64)
                                   ? true
                                   : dp->topoCache.LowHitNewAnalysisAllowed(false));
                    if (allowAnalysis) {
                        std::optional<mh::dxil::StaticTopologyInfo> info;
                        bool performed = false;
                        AnalyzeMsTopoForHash(e->msHash64, info, performed);
                        if (performed) dp->topoCache.NoteLowHitNewAnalysis();
                        TopoDeps computed{};
                        if (info.has_value() && e->rsInfo) {
                            computed = ResolveTopoDeps(*info, e->rsInfo->params);
                        }
                        e->topoDeps = computed;
                        e->topoAnalysisSuppressed = false;
                    } else {
                        e->topoAnalysisSuppressed = true;
                        lowHitBlocked = true;
                    }
                }
                if (!lowHitBlocked && e->topoDeps.has_value()) {
                    depsResolved = e->topoDeps->eligible;
                }
            }
            if (!lowHitBlocked && depsResolved) {
                const TopoDeps& deps = *e->topoDeps;
                const uint64_t psoKey = e->meshGroupId != 0u ? e->meshGroupId : e->layoutHash;
                bool dynSkip = false;
                std::optional<uint64_t> depsHashOpt;
                if (dp->topoCache.TopoDynamicShouldSkip(psoKey)) {
                    NoteTopoDynamicSkip();
                    dynSkip = true;
                } else {
                    depsHashOpt = BuildTopoDepsKeyInto(deps, s->gfx, &IsUploadHeapVa,
                                                       dp->topoTrackedVasScratch);
                }
                if (!dynSkip && depsHashOpt.has_value()) {
                    const uint64_t depsHash = *depsHashOpt;
                    const std::vector<uint64_t> trackedVasBatch = dp->topoTrackedVasScratch;
                    ID3D12PipelineState* vCs = e->fast.cs.Get();
                    ID3D12PipelineState* vGfx = e->fast.gfx.Get();
                    if (!vCs || !vGfx) {
                        g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                        return fail("variant_unavailable_complete");
                    }
                    uint32_t cxT = 0, cyT = 0, czT = 0;
                    ComputeChunkDims(x, y, z, e->fast.maxGroups, cxT, cyT, czT);
                    if (cxT > 0 && cyT > 0 && czT > 0) {
                        RefreshTopoRetire(*dp);
                        ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(self);
                        ID3D12CommandSignature* drawSigPtr = dp->drawIndexedSig.Get();
                        const bool needCompact = !deps.noDegenerates;
                        // Fase 1: all-hit estable (activa y table-independent).
                        bool allStableHits = true;
                        for (UINT bz = 0; bz < z && allStableHits; bz += czT) {
                            for (UINT by = 0; by < y && allStableHits; by += cyT) {
                                for (UINT bx = 0; bx < x; bx += cxT) {
                                    const UINT bnx = (std::min)(cxT, x - bx);
                                    const UINT bny = (std::min)(cyT, y - by);
                                    const UINT bnz = (std::min)(czT, z - bz);
                                    const TopologyCacheKey bkey{psoKey, bx, by, bz, bnx, bny, bnz, depsHash};
                                    if (!dp->topoCache.ActiveIsTableIndependent(bkey)) {
                                        allStableHits = false;
                                        break;
                                    }
                                }
                            }
                        }
                        std::vector<std::optional<TopoMissPlan>> prePlans;
                        bool preAnyActive = false;
                        bool budgetPlanOk = true;
                        uint64_t requiredBytes = 0ull;
                        bool budgetOk = true;
                        if (!allStableHits) {
                            const uint64_t fx = (static_cast<uint64_t>(x) + cxT - 1u) / cxT;
                            const uint64_t fy = (static_cast<uint64_t>(y) + cyT - 1u) / cyT;
                            const uint64_t fz = (static_cast<uint64_t>(z) + czT - 1u) / czT;
                            const uint64_t totalChunks =
                                fx > UINT64_MAX / (fy ? fy : 1u)
                                    ? UINT64_MAX
                                    : (fy > UINT64_MAX / (fz ? fz : 1u) ? UINT64_MAX : fx * fy * fz);
                            if (totalChunks > kMaxTopoBatchChunks) {
                                budgetPlanOk = false;
                                budgetOk = false;
                            } else {
                                prePlans.resize(static_cast<size_t>(totalChunks));
                                std::vector<TopologyCacheKey> touched;
                                touched.reserve(64);
                                size_t chunkI = 0;
                                bool planFailed = false;
                                for (UINT bz = 0; bz < z && !planFailed; bz += czT) {
                                    for (UINT by = 0; by < y && !planFailed; by += cyT) {
                                        for (UINT bx = 0; bx < x; bx += cxT) {
                                            const UINT bnx = (std::min)(cxT, x - bx);
                                            const UINT bny = (std::min)(cyT, y - by);
                                            const UINT bnz = (std::min)(czT, z - bz);
                                            const TopologyCacheKey bkey{psoKey, bx, by, bz, bnx, bny, bnz, depsHash};
                                            const std::optional<bool> hasTable =
                                                dp->topoCache.ActiveHasTableDep(bkey);
                                            if (hasTable.has_value()) {
                                                preAnyActive = true;
                                                touched.push_back(bkey);
                                                if (!*hasTable) {
                                                    ++chunkI;
                                                    continue;
                                                }
                                            }
                                            ++dp->topoPlanCalls;
                                            const std::optional<TopoMissPlan> bplanOpt = PlanTopoMiss(
                                                bnx, bny, bnz, e->fast.maxPrims, deps.maxVerts,
                                                e->fast.maxGroups, e->fast.indexR16, needCompact);
                                            if (!bplanOpt.has_value()) {
                                                budgetPlanOk = false;
                                                planFailed = true;
                                                break;
                                            }
                                            if (chunkI < prePlans.size()) prePlans[chunkI] = bplanOpt;
                                            const uint64_t chunkCost =
                                                bplanOpt->allocBytes > ~0ull - 256ull
                                                    ? ~0ull
                                                    : bplanOpt->allocBytes + 256ull;
                                            requiredBytes = requiredBytes > ~0ull - chunkCost
                                                                ? ~0ull
                                                                : requiredBytes + chunkCost;
                                            ++chunkI;
                                        }
                                    }
                                }
                                if (budgetPlanOk) {
                                    ++dp->topoCanAdmitCalls;
                                    budgetOk = dp->topoCache.CanAdmitBatch(touched, requiredBytes);
                                } else {
                                    budgetOk = false;
                                }
                            }
                        }
                        if (!budgetPlanOk) {
                            if (g_topoPlanSkipLog.Allow()) {
                                Diag("warn",
                                     std::string("emu: TopologyCache omitido (limites/plan invalido nx=") +
                                         std::to_string(x) + " ny=" + std::to_string(y) +
                                         " nz=" + std::to_string(z) +
                                         " max_prims=" + std::to_string(e->fast.maxPrims) +
                                         " max_verts=" + std::to_string(deps.maxVerts) +
                                         " max_groups=" + std::to_string(e->fast.maxGroups) +
                                         "); fallback a FAST dinamico");
                            }
                        } else if (!budgetOk) {
                            if (mh::CaptureIsEnabled() || g_topoBudgetLog.Allow()) {
                                Diag("warn",
                                     "emu: TopologyCache sin presupuesto VRAM (requiere=" +
                                         std::to_string(requiredBytes) + ", activo+pendiente=" +
                                         std::to_string(dp->topoCache.totalBytes()) +
                                         "); fallback a FAST dinamico");
                            }
                        }
                        bool handledAll = true;
                        bool emittedAny = false;
                        bool anyHit = false;
                        size_t topoChunkI = 0;
                        if (budgetOk) {
                        for (UINT oz = 0; oz < z && handledAll; oz += czT) {
                            for (UINT oy = 0; oy < y && handledAll; oy += cyT) {
                                for (UINT ox = 0; ox < x; ox += cxT) {
                                    const UINT nx = (std::min)(cxT, x - ox);
                                    const UINT ny = (std::min)(cyT, y - oy);
                                    const UINT nz = (std::min)(czT, z - oz);
                                    const size_t chunkIndex = topoChunkI++;
                                    std::optional<TopoMissPlan> planOpt;
                                    if (chunkIndex < prePlans.size() && prePlans[chunkIndex].has_value()) {
                                        planOpt = prePlans[chunkIndex];
                                    } else {
                                        ++dp->topoPlanCalls;
                                        planOpt = PlanTopoMiss(
                                            nx, ny, nz, e->fast.maxPrims, deps.maxVerts,
                                            e->fast.maxGroups, e->fast.indexR16, needCompact);
                                    }
                                    if (!planOpt.has_value()) {
                                        if (g_topoPlanSkipLog.Allow()) {
                                            Diag("warn",
                                                 std::string("emu: TopologyCache omitido (limites/plan invalido nx=") +
                                                     std::to_string(nx) + " ny=" + std::to_string(ny) +
                                                     " nz=" + std::to_string(nz) +
                                                     " max_prims=" + std::to_string(e->fast.maxPrims) +
                                                     " max_verts=" + std::to_string(deps.maxVerts) +
                                                     " max_groups=" + std::to_string(e->fast.maxGroups) +
                                                     "); fallback a FAST dinamico");
                                        }
                                        handledAll = false;
                                        break;
                                    }
                                    const TopoMissPlan& plan = *planOpt;
                                    const uint64_t maxIndices64 = plan.maxIndices;
                                    const TopologyCacheKey key{psoKey, ox, oy, oz, nx, ny, nz, depsHash};
                                    const UINT off6[6] = {ox, oy, oz, nx, ny, nz};
                                    uint64_t hitEntryId = 0;
                                    TopoGpuEntry* hitEntry = nullptr;
                                    {
                                        auto got = dp->topoCache.GetMutWithId(key);
                                        hitEntryId = got.first;
                                        hitEntry = got.second;
                                    }
                                    const bool hitEntryValid = hitEntry != nullptr &&
                                                               hitEntry->ibRes.Get() != nullptr &&
                                                               hitEntry->ibVa != 0 && hitEntry->dimsVa != 0 &&
                                                               hitEntry->offVa != 0 && hitEntry->ibSizeBytes != 0 &&
                                                               hitEntry->ibFmt ==
                                                                   static_cast<uint32_t>(DXGI_FORMAT_R16_UINT);
                                    if (hitEntryValid) {
                                        s->emuDevice = dp->key;
                                        // Promocion asincrona (sin esperas): solo si el slot
                                        // fue enviado y su fence propia completo.
                                        if (!hitEntry->resolvedIndexCount.has_value() &&
                                            hitEntry->pendingRb.has_value()) {
                                            const uint64_t completedTopoFv =
                                                dp->topoFence ? dp->topoFence->GetCompletedValue() : 0ull;
                                            bool stale = false;
                                            const bool promoted = TryPromotePendingRb(
                                                *hitEntry, dp->topoCompactor.rbSlots,
                                                dp->topoCompactor.countRbPtr, completedTopoFv, &stale);
                                            if (!promoted && stale && g_topoRbStaleLog.Allow()) {
                                                Diag("warn", "emu: TopologyCache pendingRb obsoleto (slot "
                                                             "reciclado/reset); se usa conteo sin compactar");
                                            }
                                        }
                                        const uint64_t ibVa = hitEntry->ibVa;
                                        const uint32_t ibSize = hitEntry->ibSizeBytes;
                                        const uint32_t ibFmt = hitEntry->ibFmt;
                                        const uint64_t dimsVa = hitEntry->dimsVa;
                                        const uint64_t offVa = hitEntry->offVa;
                                        const std::optional<uint32_t> resolved = hitEntry->resolvedIndexCount;
                                        if (!s->pendingDispatches.empty()) {
                                            FlushPendingDispatchesLocked(cl, *s, *dp, ops);
                                        }
                                        const bool needGfxRs = !s->emuActive || s->emuBoundGfxRs != e->gfxRs;
                                        const bool needArgs = needGfxRs || s->emuBoundArgsVer != s->stateVer;
                                        const bool needIb = !s->emuActive || s->emuBoundScratchVA != ibVa ||
                                                            s->emuBoundIbSize != ibSize ||
                                                            s->emuBoundIbFmt != ibFmt;
                                        const bool needOff =
                                            needGfxRs || !s->emuBoundOffValid ||
                                            std::memcmp(s->emuBoundOff, off6, sizeof(off6)) != 0;
                                        std::vector<std::pair<UINT, uint64_t>> shrinkVas;
                                        if (needArgs && e->gfxCbvShrink && !e->gfxCbvShrink->empty()) {
                                            const auto vas = UploadShrinkCbPlan(*dp, *s, ops, s->gfx,
                                                                                e->gfxParamMap.get(),
                                                                                *e->gfxCbvShrink);
                                            if (!vas.has_value()) {
                                                // Sin slot para CBV shrink: no omitir el
                                                // draw; caer a la ruta dinamica FAST.
                                                handledAll = false;
                                                break;
                                            }
                                            shrinkVas = std::move(*vas);
                                        }
                                        track::SetEmuActive(*s, true);
                                        // TopologyCache HIT (Tier-0 Indexed): solo graphics.
                                        s->graphics_state_dirty = true;
                                        if (needGfxRs) {
                                            s->emuBoundGfxArgs.clear();
                                            ops.setGraphicsRootSignature(cl, e->gfxRs);
                                            TraceRsEvent(cl, "emu_gfx_rs", true, e->gfxRs);
                                            s->emuBoundGfxRs = e->gfxRs;
                                        }
                                        if (needGfxRs || needOff) {
                                            ops.setGraphicsRootShaderResourceView(
                                                cl, static_cast<UINT>(e->emuArgsGfx), dimsVa);
                                        }
                                        if (needArgs) {
                                            BindRootArgsImpl(cl, ops, s->gfx, true, e->gfxParamMap.get(),
                                                             e->gfxCbvShrink.get(), &shrinkVas,
                                                             &s->emuBoundGfxArgs);
                                            s->emuBoundArgsVer = s->stateVer;
                                        }
                                        if (!s->emuBoundTopoTri) {
                                            ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                                            s->emuBoundTopoTri = true;
                                        }
                                        ops.setPipelineState(cl, vGfx);
                                        if (needIb) {
                                            D3D12_INDEX_BUFFER_VIEW ibv{};
                                            ibv.BufferLocation = ibVa;
                                            ibv.SizeInBytes = ibSize;
                                            ibv.Format = static_cast<DXGI_FORMAT>(ibFmt);
                                            ops.iasetIndexBuffer(cl, &ibv);
                                            s->emuBoundScratchVA = ibVa;
                                            s->emuBoundIbSize = ibSize;
                                            s->emuBoundIbFmt = ibFmt;
                                        }
                                        if (needOff) {
                                            (void)BindGraphicsOffImpl(cl, ops, static_cast<UINT>(e->emuOffGfx), off6,
                                                                      offVa, e->offIsCbv);
                                            s->emuBoundOffValid = true;
                                            std::memcpy(s->emuBoundOff, off6, sizeof(off6));
                                        }
                                        const uint32_t maxIdxU32 = static_cast<uint32_t>(maxIndices64);
                                        const auto sanitized = SanitizeResolvedIndexCount(resolved, maxIdxU32);
                                        const uint32_t drawCnt = sanitized.first;
                                        if (sanitized.second) LogTopoResolvedClamped(resolved.value_or(0u), maxIdxU32);
                                        ops.drawIndexedInstanced(cl, drawCnt, 1, 0, 0, 0);
                                        emittedAny = true;
                                        anyHit = true;
                                        s->noteTopoUsed(key, hitEntryId);
                                        dp->topoCache.MarkUsed(hitEntryId);
                                        // ExecuteCommandLists debe localizar el
                                        // device de esta CL incluso en hits puros.
                                        {
                                            const bool cap = mh::CaptureIsEnabled();
                                            if (cap || g_topoCacheLog.Allow()) {
                                                std::string cntStr = resolved.has_value()
                                                    ? ("Some(" + std::to_string(*resolved) + ")")
                                                    : std::string("None");
                                                std::string msg =
                                                    std::string("emu: DispatchMesh emulado variant=FAST topo_cache=hit compact=") +
                                                    (needCompact ? "true" : "false") + " count=" + cntStr;
                                                if (cap) {
                                                    const uint64_t seq =
                                                        g_topoCacheSeq.fetch_add(1, std::memory_order_relaxed) + 1;
                                                    msg += " seq=" + std::to_string(seq);
                                                }
                                                Diag("info", msg);
                                            }
                                        }
                                        continue;
                                    }
                                    // Cache MISS (Frame 1): construir IB persistente + dims (32 B en UPLOAD 256 B).
                                    if (!ops.createBuffer) {
                                        handledAll = false;
                                        break;
                                    }
                                    if (needCompact && !EnsureTopoCompactor(*dp, ops)) {
                                        handledAll = false;
                                        break;
                                    }
                                    ID3D12Resource* scratchRes = dp->scratch.Get();
                                    if (needCompact && (!scratchRes || !drawSigPtr)) {
                                        handledAll = false;
                                        break;
                                    }
                                    const uint64_t idxBytesAligned = plan.idxBytesAligned;
                                    const uint64_t argsOff = plan.argsOff;
                                    const uint64_t numBlocks = plan.numBlocks;
                                    const uint64_t blocksOff = plan.blocksOff;
                                    const uint64_t allocBytes = plan.allocBytes;
                                    // Hotfix v0.10.9: plan de CBV shrink para el frame MISS
                                    // antes de grabar comandos (si no hay slot -> fallback).
                                    std::vector<std::pair<UINT, uint64_t>> shrinkVasMiss;
                                    if (e->gfxCbvShrink && !e->gfxCbvShrink->empty()) {
                                        const auto vas = UploadShrinkCbPlan(*dp, *s, ops, s->gfx,
                                                                            e->gfxParamMap.get(), *e->gfxCbvShrink);
                                        if (!vas.has_value()) {
                                            handledAll = false;
                                            break;
                                        }
                                        shrinkVasMiss = std::move(*vas);
                                    }
                                    ID3D12Resource* rawIb = nullptr;
                                    const HRESULT hrIb = ops.createBuffer(
                                        dp->dev.Get(), D3D12_HEAP_TYPE_DEFAULT, allocBytes,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_STATE_COMMON, &rawIb);
                                    if (FAILED(hrIb) || !rawIb) {
                                        if (rawIb) rawIb->Release();
                                        handledAll = false;
                                        break;
                                    }
                                    TopoComPtr<ID3D12Resource> ibRes;
                                    ibRes.Attach(rawIb);
                                    {
                                        // Los buffers no admiten estado inicial UAV (se crean
                                        // en COMMON); transicionar antes del primer uso como
                                        // UAV evita el warning 1328 del Debug Layer.
                                        const D3D12_RESOURCE_BARRIER tbInit = MakeTransition(
                                            ibRes.Get(), D3D12_RESOURCE_STATE_COMMON,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                        ops.resourceBarrier(cl, 1, &tbInit);
                                    }
                                    const uint64_t ibVa = ibRes->GetGPUVirtualAddress();
                                    if (ibVa == 0ull) {
                                        handledAll = false;
                                        break;
                                    }
                                    ID3D12Resource* rawDims = nullptr;
                                    const HRESULT hrDm = ops.createBuffer(
                                        dp->dev.Get(), D3D12_HEAP_TYPE_UPLOAD, 256ull, D3D12_RESOURCE_FLAG_NONE,
                                        D3D12_RESOURCE_STATE_GENERIC_READ, &rawDims);
                                    if (FAILED(hrDm) || !rawDims) {
                                        if (rawDims) rawDims->Release();
                                        handledAll = false;
                                        break;
                                    }
                                    TopoComPtr<ID3D12Resource> dimsRes;
                                    dimsRes.Attach(rawDims);
                                    void* mapped = nullptr;
                                    const D3D12_RANGE zr{0, 0};
                                    const HRESULT hrM = dimsRes->Map(0, &zr, &mapped);
                                    if (FAILED(hrM) || !mapped) {
                                        handledAll = false;
                                        break;
                                    }
                                    {
                                        UINT* p = static_cast<UINT*>(mapped);
                                        for (size_t j = 0; j < 6; ++j) p[j] = off6[j];
                                        UINT* dims = p + kUploadDimsU32Offset;
                                        dims[0] = nx;
                                        dims[1] = ny;
                                        dims[2] = nz;
                                        dims[3] = 0u;
                                        dims[4] = PackFastUdivMagic(nx);
                                        dims[5] = PackFastUdivMagic(ny);
                                        dims[6] = 0u;
                                        dims[7] = 0u;
                                        dimsRes->Unmap(0, nullptr);
                                    }
                                    const uint64_t baseVa = dimsRes->GetGPUVirtualAddress();
                                    if (baseVa == 0ull) {
                                        handledAll = false;
                                        break;
                                    }
                                    const uint64_t dimsVa = baseVa + kUploadDimsOffset;
                                    const uint64_t offVa = baseVa;

                                    if (!s->pendingDispatches.empty()) {
                                        FlushPendingDispatchesLocked(cl, *s, *dp, ops);
                                    }
                                    s->emuDevice = dp->key;
                                    // Hotfix v0.10.9 (Bloque 2): el compactor usa un
                                    // item scratch aislado de esta CL (FAST slot),
                                    // igual que el resto de secuencias emuladas.
                                    uint64_t scratchBaseOffMiss = 0ull;
                                    if (needCompact) {
                                        const uint64_t usedIdxMissAligned =
                                            plan.maxIndices > (~0ull - 255ull) / 2ull
                                                ? ~0ull
                                                : ((plan.maxIndices * 2ull + 255ull) & ~255ull);
                                        const uint64_t usedIdxMiss =
                                            usedIdxMissAligned > 256ull ? usedIdxMissAligned : 256ull;
                                        ScratchSlotAlloc scratchAlloc{};
                                        if (!AllocClScratchItem(*dp, *s, true, usedIdxMiss,
                                                                static_cast<uint64_t>(e->fast.idxRegion), 0ull,
                                                                e->fast.compacted,
                                                                static_cast<uint64_t>(e->fast.vertexBytes),
                                                                scratchAlloc)) {
                                            handledAll = false;
                                            break;
                                        }
                                        scratchBaseOffMiss = scratchAlloc.baseOffset;
                                    }
                                    track::SetEmuActive(*s, true);
                                    s->compute_state_dirty = true;
                                    s->graphics_state_dirty = true;
                                    std::optional<uint32_t> resolvedCnt;
                                    std::optional<TopoRbHandle> pendingRb;
                                    // Delta-binding: el MISS re-bindea ambos stages desde
                                    // cero (incluido el compactor); caches limpias.
                                    s->emuBoundGfxArgs.clear();
                                    s->emuBoundCmpArgs.clear();

                                    ops.setComputeRootSignature(cl, e->computeRs);
                                    TraceRsEvent(cl, "emu_cs_rs", false, e->computeRs);
                                    BindRootArgsImpl(cl, ops, s->gfx, false, e->computeParamMap.get());
                                    ops.setPipelineState(cl, vCs);
                                    ops.setComputeRootShaderResourceView(
                                        cl, static_cast<UINT>(e->emuArgsCompute), dimsVa);
                                    (void)BindComputeOffImpl(cl, ops, static_cast<UINT>(e->emuOffCompute), off6,
                                                             offVa, e->offIsCbv);
                                    if (!needCompact) {
                                        // FAST CS directo sobre el IB persistente.
                                        ops.setComputeRootUnorderedAccessView(
                                            cl, static_cast<UINT>(e->emuUav), ibVa);
                                        ops.dispatch(cl, nx, ny, nz);
                                        const D3D12_RESOURCE_BARRIER tb = MakeTransition(
                                            ibRes.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_INDEX_BUFFER |
                                                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                                        ops.resourceBarrier(cl, 1, &tb);
                                        resolvedCnt = static_cast<uint32_t>(maxIndices64);
                                    } else {
                                        // FAST CS hacia scratch (item propio de la CL),
                                        // luego compactacion de 3 pasos hacia ibRes.
                                        D3D12_RESOURCE_STATES scratchState = s->emuScratchState;
                                        if (scratchState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                                            const D3D12_RESOURCE_BARRIER tb = MakeTransition(
                                                scratchRes, scratchState,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                            ops.resourceBarrier(cl, 1, &tb);
                                            scratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                                        } else {
                                            const D3D12_RESOURCE_BARRIER ub = MakeUavBarrier(scratchRes);
                                            ops.resourceBarrier(cl, 1, &ub);
                                        }
                                        s->emuScratchState = scratchState;
                                        const uint64_t scratchVA = dp->scratchVA + scratchBaseOffMiss;
                                        ops.setComputeRootUnorderedAccessView(
                                            cl, static_cast<UINT>(e->emuUav), scratchVA);
                                        ops.dispatch(cl, nx, ny, nz);
                                        {
                                            const D3D12_RESOURCE_BARRIER tbSr = MakeTransition(
                                                scratchRes, scratchState,
                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                                            ops.resourceBarrier(cl, 1, &tbSr);
                                            scratchState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                            s->emuScratchState = scratchState;
                                        }
                                        ID3D12RootSignature* compRs = dp->topoCompactor.rs.Get();
                                        ID3D12PipelineState* pCnt = dp->topoCompactor.psoCount.Get();
                                        ID3D12PipelineState* pScn = dp->topoCompactor.psoScan.Get();
                                        ID3D12PipelineState* pSct = dp->topoCompactor.psoScatter.Get();
                                        const UINT cfg[4] = {static_cast<UINT>(plan.maxPrimsTotal),
                                                             static_cast<UINT>(numBlocks),
                                                             static_cast<UINT>(argsOff),
                                                             static_cast<UINT>(blocksOff)};
                                        ops.setComputeRootSignature(cl, compRs);
                                        TraceRsEvent(cl, "compactor_rs", false, compRs);
                                        ops.setComputeRoot32BitConstants(cl, 0, 4, cfg, 0);
                                        ops.setComputeRootShaderResourceView(cl, 1, scratchVA);
                                        ops.setComputeRootUnorderedAccessView(cl, 2, ibVa);

                                        ops.setPipelineState(cl, pCnt);
                                        ops.dispatch(cl, static_cast<UINT>(numBlocks), 1, 1);
                                        const D3D12_RESOURCE_BARRIER ub1 = MakeUavBarrier(ibRes.Get());
                                        ops.resourceBarrier(cl, 1, &ub1);

                                        ops.setPipelineState(cl, pScn);
                                        ops.dispatch(cl, 1, 1, 1);
                                        const D3D12_RESOURCE_BARRIER ub2 = MakeUavBarrier(ibRes.Get());
                                        ops.resourceBarrier(cl, 1, &ub2);

                                        ops.setPipelineState(cl, pSct);
                                        ops.dispatch(cl, static_cast<UINT>(numBlocks), 1, 1);

                                        const D3D12_RESOURCE_BARRIER tbIb = MakeTransition(
                                            ibRes.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_INDEX_BUFFER |
                                                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
                                                D3D12_RESOURCE_STATE_COPY_SOURCE);
                                        // Hotfix v0.10.9 (Bloque 2): toda secuencia
                                        // emulada termina en kEmuScratchRead (incluida
                                        // la transicion final tras el compactor).
                                        const D3D12_RESOURCE_BARRIER tbScratchRd =
                                            MakeTransition(scratchRes, scratchState, kScratchRead);
                                        const D3D12_RESOURCE_BARRIER barsEnd[2] = {tbIb, tbScratchRd};
                                        ops.resourceBarrier(cl, 2, barsEnd);
                                        s->emuScratchState = kScratchRead;

                                        // Readback asincrono de 4 B (live_index_count).
                                        // Reserva un slot solo si hay libre o reclamable
                                        // (submitted + fence completa); nunca reutiliza un
                                        // slot con fence incompleta.
                                        if (dp->topoCompactor.countRb && dp->topoCompactor.countRbPtr) {
                                            const uint64_t completedTopoFv =
                                                dp->topoFence ? dp->topoFence->GetCompletedValue() : 0ull;
                                            TopoRbHandle rbHandle{};
                                            if (dp->topoCompactor.rbSlots.Reserve(completedTopoFv, &rbHandle)) {
                                                ops.copyBufferRegion(cl, dp->topoCompactor.countRb.Get(),
                                                                     static_cast<UINT64>(rbHandle.slot) * 4ull,
                                                                     ibRes.Get(), argsOff, 4);
                                                s->topoRbSlots.emplace_back(rbHandle.slot, rbHandle.token);
                                                pendingRb = rbHandle;
                                            } else if (g_topoRbFullLog.Allow()) {
                                                Diag("warn", "emu: TopologyCache sin slots de readback reservables; "
                                                             "se usa conteo sin compactar");
                                            }
                                        }
                                    }

                                    // Draw grafico en el frame MISS.
                                    ops.setGraphicsRootSignature(cl, e->gfxRs);
                                    TraceRsEvent(cl, "emu_gfx_rs", true, e->gfxRs);
                                    BindRootArgsImpl(cl, ops, s->gfx, true, e->gfxParamMap.get(),
                                                     e->gfxCbvShrink.get(), &shrinkVasMiss);
                                    ops.setGraphicsRootShaderResourceView(
                                        cl, static_cast<UINT>(e->emuArgsGfx), dimsVa);
                                    ops.setPipelineState(cl, vGfx);
                                    ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                                    {
                                        D3D12_INDEX_BUFFER_VIEW ibv{};
                                        ibv.BufferLocation = ibVa;
                                        ibv.SizeInBytes = static_cast<UINT>(idxBytesAligned);
                                        ibv.Format = DXGI_FORMAT_R16_UINT;
                                        ops.iasetIndexBuffer(cl, &ibv);
                                    }
                                    (void)BindGraphicsOffImpl(cl, ops, static_cast<UINT>(e->emuOffGfx), off6,
                                                              offVa, e->offIsCbv);
                                    const uint32_t missMaxIdxU32 = static_cast<uint32_t>(maxIndices64);
                                    const auto missSanitized =
                                        SanitizeResolvedIndexCount(resolvedCnt, missMaxIdxU32);
                                    if (missSanitized.second) {
                                        LogTopoResolvedClamped(resolvedCnt.value_or(0u), missMaxIdxU32);
                                    }
                                    ops.drawIndexedInstanced(cl, missSanitized.first, 1, 0, 0, 0);
                                    emittedAny = true;

                                    s->emuBoundComputeRs = nullptr;
                                    s->emuBoundGfxRs = e->gfxRs;
                                    s->emuBoundArgsVer = s->stateVer;
                                    s->emuBoundTopoTri = true;
                                    s->emuBoundScratchVA = ibVa;
                                    s->emuBoundIbSize = static_cast<uint32_t>(idxBytesAligned);
                                    s->emuBoundIbFmt = static_cast<uint32_t>(DXGI_FORMAT_R16_UINT);
                                    s->emuBoundOffValid = true;
                                    std::memcpy(s->emuBoundOff, off6, sizeof(off6));
                                    // Igual que Rust: el MISS no deja cache delta
                                    // (el compactor pudo cambiar el compute RS).
                                    s->emuBoundGfxArgs.clear();
                                    s->emuBoundCmpArgs.clear();

                                    TopoGpuEntry newEntry;
                                    newEntry.ibRes = std::move(ibRes);
                                    newEntry.ibVa = ibVa;
                                    newEntry.ibSizeBytes = static_cast<uint32_t>(idxBytesAligned);
                                    newEntry.ibFmt = static_cast<uint32_t>(DXGI_FORMAT_R16_UINT);
                                    newEntry.argsOffset = argsOff;
                                    newEntry.dimsRes = std::move(dimsRes);
                                    newEntry.dimsVa = dimsVa;
                                    newEntry.offVa = offVa;
                                    newEntry.resolvedIndexCount = resolvedCnt;
                                    newEntry.pendingRb = pendingRb;
                                    const bool staleTableInvalidated =
                                        dp->topoCache.LastLookupInvalidatedTable();
                                    const auto inserted = dp->topoCache.InsertOrDeferFresh(
                                        key, std::move(newEntry),
                                        std::vector<uint64_t>(trackedVasBatch), deps.hasTableDep,
                                        allocBytes + 256ull);
                                    // Insert activo arranca con pending_uses=0 y se
                                    // marca una vez aqui; un diferido (hold_retired)
                                    // ya lleva 1 uso sin sellar bajo su propio id.
                                    if (inserted.second) dp->topoCache.MarkUsed(inserted.first);
                                    s->noteTopoUsed(key, inserted.first);
                                    s->noteTopoCreated(key, inserted.first);
                                    {
                                        const bool cap = mh::CaptureIsEnabled();
                                        if (cap || g_topoCacheLog.Allow()) {
                                            std::string msg =
                                                std::string("emu: DispatchMesh emulado variant=FAST topo_cache=miss compact=") +
                                                (needCompact ? "true" : "false") +
                                                " bytes=" + std::to_string(allocBytes);
                                            if (cap) {
                                                const uint64_t seq =
                                                    g_topoCacheSeq.fetch_add(1, std::memory_order_relaxed) + 1;
                                                msg += " seq=" + std::to_string(seq) +
                                                       " has_table_dep=" + (deps.hasTableDep ? "true" : "false") +
                                                       " stale_invalidation=" +
                                                       (staleTableInvalidated ? "true" : "false");
                                            }
                                            Diag("info", msg);
                                        }
                                    }
                                }
                            }
                        }
                        }  // if (budgetOk)
                        const TopoDynamicSig dynamicSig{depsHash, x, y, z, cxT, cyT, czT};
                        if (budgetOk) {
                            if (anyHit || allStableHits) {
                                dp->topoCache.TopoDynamicRecordHit(psoKey);
                                s->noteTopoHit();
                            } else if (emittedAny) {
                                dp->topoCache.TopoDynamicRecordAllMiss(psoKey, dynamicSig);
                                s->noteTopoAllMiss();
                            }
                            if (handledAll) {
                                if (outReason) *outReason = "none";
                                return true;
                            }
                            if (emittedAny) {
                                if (g_topoPartialLog.Allow()) {
                                    Diag("warn", "emu: DispatchMesh Tier-0 Indexed fallo parcial tras emitir chunks; "
                                                 "sin fallback (evita doble draw)");
                                }
                                if (outReason) *outReason = "none";
                                return true;
                            }
                        } else if (budgetPlanOk && !preAnyActive) {
                            dp->topoCache.TopoDynamicRecordAllMiss(psoKey, dynamicSig);
                            s->noteTopoAllMiss();
                        }
                    }
                }
            }
        }

        if (choice == VariantChoice::kNone) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: sin variante FAST/FALLBACK valida; draw saltado");
            return fail("variant_none");
        }
        const VariantInfo& v = (choice == VariantChoice::kFast) ? e->fast : e->fallback;
        if (!v.cs || !v.gfx || v.maxGroups == 0 || v.maxPrims == 0) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: variante seleccionada incompleta; draw saltado");
            return fail("variant_unavailable_complete");
        }
        // Hito 5B: la ruta compacted usa ExecuteIndirect(DRAW_INDEXED), que
        // requiere la firma interna del dispositivo.
        if (v.compacted && !dp->drawIndexedSig) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow())
                Diag("warn", "emu: variante compacted sin drawIndexedSig; draw saltado");
            return fail("device_scratch_missing");
        }
        // Hito 7 Fase 3: la ruta AS+MS requiere asCsPso, zeroBlob, firmas internas
        // y buffer asDispatchArgBuf.
        if (e->hasAs && (!e->asCsPso || !dp->zeroBlob || !dp->dispatchSig || !dp->drawIndexedSig ||
                         !dp->asDispatchArgBuf)) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            if (g_skipNoVariantLog.Allow())
                Diag("warn", "emu: variante AS+MS incompleta; draw saltado");
            return fail("as_resources_missing");
        }
        if (!dp->scratch || !dp->zeroBlob || !dp->drawIndexedSig) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            return fail("device_scratch_missing");
        }

        uint32_t cx = 0, cy = 0, cz = 0;
        if (e->hasAs) {
            cx = x;
            cy = y;
            cz = z;
        } else {
            ComputeChunkDims(x, y, z, v.maxGroups, cx, cy, cz);
        }
        if (cx == 0 || cy == 0 || cz == 0) {
            g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
            return fail("zero_dispatch_dims");
        }

        // Fail-safe defensivo: DrawIndexedInstanced recibe IndexCountPerInstance
        // como UINT. Si el chunk maximo excediera 0xFFFFFFFF indices no se puede
        // emitir el draw; se rechaza antes de reservar slots del upload ring o
        // tocar el estado del scratch (asi no queda ningun recurso reservado y el
        // retorno false es coherente con HandleDispatchMesh). La ruta compacted
        // y la ruta AS+MS usan ExecuteIndirect: no aplica.
        const uint64_t vertsPerPrim = e->isLine ? 2ull : 3ull;
        if (!v.compacted && !e->hasAs) {
            const uint64_t maxPrims3 = static_cast<uint64_t>(v.maxPrims) * vertsPerPrim;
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
                return fail("chunk_overflow");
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
        // Hotfix v0.10.8 (Bloque 2): reserva en el upload ring multi-bloque
        // (bloques de 4096 slots creados bajo demanda hasta 32 = 131072 slots).
        // Los slots se reciclan solo si su fence de GPU completo; nunca se
        // omite un draw por anillo lleno mientras queden bloques por crear.
        // Hotfix v0.10.9 (auditoria MEDIO): fijar emuDevice antes de reservar
        // slots del upload ring (ruta generica/fusion).
        s->emuDevice = dp->key;  // clave ID3D12Device* (misma que DevState::map)
        const size_t oldSlotCount = s->emuUploadSlots.size();
        uint64_t acceptedChunks = 0;
        {
            if (totalChunks > 0) {
                const uint64_t capWant =
                    totalChunks < static_cast<uint64_t>(kUploadMaxSlots) ? totalChunks
                                                                          : static_cast<uint64_t>(kUploadMaxSlots);
                const size_t need = oldSlotCount + static_cast<size_t>(capWant);
                if (s->emuUploadSlots.capacity() < need) s->emuUploadSlots.reserve(need);
            }
            std::lock_guard<std::mutex> ulk(dp->uploadMu);
            acceptedChunks = ReserveUploadSlotsLocked(*dp, *s, totalChunks, ops);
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
            return fail("upload_ring_full");
        }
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
                             " auto_fast=" + (e->autoFast ? "1" : "0") +
                             " nan_free=" + (e->fast.available && e->fast.nanFree ? "1" : "0") +
                             " fast_flags=" + Hex32(e->fast.available ? e->fast.flags : 0u) +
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
        const D3D12_GPU_VIRTUAL_ADDRESS scratchRootVA = dp->scratchVA;
        (void)kDrawArgsOffset;

        // Hito 7 Fase 1: dirty-tracking + lazy restore en la CL. Si dos
        // DispatchMesh consecutivos comparten computeRs/gfxRs/stateVer/scratch/
        // IB/topologia, se omiten los 8 binds invariantes y el restore final.
        const DXGI_FORMAT ibFmt = v.indexR16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;

        // Hito 8A: Barrier Fusion — encola chunks compatibles en el anillo scratch
        // multi-slot (CS_1..CS_N -> 1 sola barrera -> VS_1..VS_N).
        const bool canFuse = BarrierFusionEnabled() && !e->hasAs && dp->scratchRingSlots > 1u;
        const bool isFast = (choice == VariantChoice::kFast);
        // Indice lineal de chunk compartido por fusion e inmediata: cada chunk
        // se mapea a un unico upload slot y se emite exactamente una vez aunque
        // la fusion pare a mitad (flush/ring) y la inmediata reanude.
        size_t chunkIdx = 0;
        if (canFuse) {
            const uint64_t idxElemBytes = v.indexR16 ? 2ull : 4ull;
            bool hasGameUav = false;
            for (const auto& a : s->gfx.args) {
                if (a.kind == track::RootArg::Uav) {
                    hasGameUav = true;
                    break;
                }
            }
            const size_t maxSlots = static_cast<size_t>(acceptedChunks);
            bool allQueued = true;
            while (chunkIdx < maxSlots && static_cast<uint64_t>(chunkIdx) < totalChunks) {
                        ChunkCoord cc{};
                        if (!ChunkCoordsAt(chunkIdx, x, y, z, cx, cy, cz, &cc)) {
                            allQueued = false;
                            break;
                        }
                        const UINT ox = cc.ox;
                        const UINT oy = cc.oy;
                        const UINT oz = cc.oz;
                        const UINT nx = cc.nx;
                        const UINT ny = cc.ny;
                        const UINT nz = cc.nz;
                        const uint64_t groupsFused = static_cast<uint64_t>(nx) * ny * nz;
                        const uint64_t drawArgsBytes = v.compacted ? SatMulU64(groupsFused, 20ull) : 0ull;
                        const uint64_t rawIdx = SatMulU64(
                            SatMulU64(SatMulU64(groupsFused, static_cast<uint64_t>(v.maxPrims)), vertsPerPrim),
                            idxElemBytes);
                        const uint64_t usedIdxRaw = (std::max)(rawIdx, drawArgsBytes);
                        const uint64_t usedIdxBytes =
                            usedIdxRaw > (~0ull - 255ull) ? ~0ull : ((usedIdxRaw + 255ull) & ~255ull);
                        const bool hasFbVertLayout = !isFast && v.maxVerts > 0u && v.vertexBytes > 0u;
                        uint64_t usedVtxBytes = 0ull;
                        if (hasFbVertLayout) {
                            usedVtxBytes = SatMulU64(
                                SatMulU64(groupsFused, static_cast<uint64_t>(v.maxVerts)),
                                static_cast<uint64_t>(v.vertexBytes));
                        } else if (!isFast) {
                            usedVtxBytes = (std::min)(static_cast<uint64_t>(v.idxRegion), dp->scratchSlotStride);
                        }

                        ScratchSlotAlloc slotAlloc{};
                        bool okAlloc = AllocClScratchItem(
                            *dp, *s, isFast, usedIdxBytes, static_cast<uint64_t>(v.idxRegion), usedVtxBytes,
                            v.compacted, static_cast<uint64_t>(v.vertexBytes), slotAlloc);
                        if (!okAlloc && !s->pendingDispatches.empty()) {
                            FlushPendingDispatchesLocked(cl, *s, *dp, ops);
                            okAlloc = AllocClScratchItem(
                                *dp, *s, isFast, usedIdxBytes, static_cast<uint64_t>(v.idxRegion),
                                usedVtxBytes, v.compacted, static_cast<uint64_t>(v.vertexBytes),
                                slotAlloc);
                        }
                        if (!okAlloc) {
                            allQueued = false;
                            break;
                        }

                        const uint32_t slotId = s->emuUploadSlots[oldSlotCount + chunkIdx].slot;
                        const UINT off6[6] = {ox, oy, oz, nx, ny, nz};
                        UINT* slotDst = UploadSlotPtr(*dp, slotId);
                        WriteUploadDimsSlot(slotDst, off6, nx, ny, nz);
                        const uint64_t slotVa = UploadSlotVa(*dp, slotId);
                        const uint64_t dimsVa = slotVa + kUploadDimsOffset;

                        track::ClState::PendingDispatch pd{};
                        pd.meshGroupId = e->meshGroupId;
                        pd.layoutHash = e->layoutHash;
                        pd.computeRs = e->computeRs;
                        pd.gfxRs = e->gfxRs;
                        pd.csPso = v.cs.Get();
                        pd.gfxPso = v.gfx.Get();
                        pd.emuUav = static_cast<UINT>(e->emuUav);
                        pd.emuSrv = static_cast<UINT>(e->emuSrv);
                        pd.emuArgsGfx = static_cast<UINT>(e->emuArgsGfx);
                        pd.emuArgsCompute = static_cast<UINT>(e->emuArgsCompute);
                        pd.emuOffGfx = static_cast<UINT>(e->emuOffGfx);
                        pd.emuOffCompute = static_cast<UINT>(e->emuOffCompute);
                        pd.offIsCbv = e->offIsCbv;
                        pd.offVa = slotVa;
                        pd.gfxParamMap = e->gfxParamMap;
                        pd.computeParamMap = e->computeParamMap;
                        pd.gfxCbvShrink = e->gfxCbvShrink;
                        pd.isLine = e->isLine;
                        pd.compacted = v.compacted;
                        pd.indexOnly = isFast;
                        pd.ibFmt = static_cast<uint32_t>(ibFmt);
                        pd.idxRegion = v.idxRegion;
                        pd.maxPrims = v.maxPrims;
                        pd.nx = nx;
                        pd.ny = ny;
                        pd.nz = nz;
                        pd.ox = ox;
                        pd.oy = oy;
                        pd.oz = oz;
                        pd.dimsVa = dimsVa;
                        pd.slotAlloc = slotAlloc;
                        pd.scratchSlotVa = scratchRootVA + slotAlloc.baseOffset;
                        if (s->pendingDispatches.empty() || s->pendingLastStateVer != s->stateVer) {
                            pd.hasGfxArgsOverride = true;
                            pd.gfxArgsOverride = s->gfx;
                            if (e->gfxCbvShrink && !e->gfxCbvShrink->empty()) {
                                const auto vasOpt = UploadShrinkCbPlan(*dp, *s, ops, s->gfx,
                                                                       e->gfxParamMap.get(), *e->gfxCbvShrink);
                                if (!vasOpt.has_value()) {
                                    allQueued = false;
                                    break;
                                }
                                pd.shrinkCbVas = std::move(*vasOpt);
                            }
                        }
                        pd.stateVer = s->stateVer;
                        pd.hasGameUav = hasGameUav;
                        pd.isFast = isFast;

                        s->pendingLastStateVer = s->stateVer;
                        s->pendingAllocs.push_back(slotAlloc);
                        if (!isFast) s->emuPendingHasNonfastAlloc = true;
                        s->pendingDispatches.push_back(std::move(pd));
                        track::SetEmuActive(*s, true);
                        s->compute_state_dirty = true;
                        s->graphics_state_dirty = true;
                        track::SetHasPendingDispatches(*s, true);
                        ++chunkIdx;
            }
            if (allQueued && static_cast<uint64_t>(chunkIdx) >= totalChunks) {
                g_emulatedDispatches.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }

        // Ruta inmediata (AS+MS, fusion=off, o chunk > slot_stride).
        if (!s->pendingDispatches.empty()) {
            FlushPendingDispatchesLocked(cl, *s, *dp, ops);
        }

        // Hotfix v0.10.9 (Bloque 2): aislamiento de scratch por CL. AS+MS usa
        // la reserva exclusiva base 0 (serializada por fence entre CLs); el
        // resto usa un slot FAST o base FALLBACK propiedad de esta CL.
        uint64_t scratchBaseOff = 0ull;
        if (e->hasAs) {
            if (!EnsureClAsOwner(*dp, *s)) {
                g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: AS scratch exclusivo ocupado por otra CL; draw saltado");
                return fail("as_owner_busy");
            }
            scratchBaseOff = 0ull;
        } else {
            const uint64_t idxElemBytes = v.indexR16 ? 2ull : 4ull;
            const uint64_t groupsMax = static_cast<uint64_t>(cx) * static_cast<uint64_t>(cy) *
                                       static_cast<uint64_t>(cz);
            const uint64_t drawArgsBytes = v.compacted ? SatMulU64(groupsMax, 20ull) : 0ull;
            const uint64_t rawIdx = SatMulU64(
                SatMulU64(SatMulU64(groupsMax, static_cast<uint64_t>(v.maxPrims)), vertsPerPrim),
                idxElemBytes);
            const uint64_t rawIdxMax = (std::max)(rawIdx, drawArgsBytes);
            const uint64_t usedIdxBytes =
                rawIdxMax > (~0ull - 255ull) ? ~0ull : ((rawIdxMax + 255ull) & ~255ull);
            uint64_t usedVtxBytes = 0ull;
            if (!isFast) {
                if (v.maxVerts > 0u && v.vertexBytes > 0u) {
                    usedVtxBytes = SatMulU64(
                        SatMulU64(groupsMax, static_cast<uint64_t>(v.maxVerts)),
                        static_cast<uint64_t>(v.vertexBytes));
                } else {
                    usedVtxBytes = (std::min)(static_cast<uint64_t>(v.idxRegion), dp->scratchSlotStride);
                }
            }
            ScratchSlotAlloc immediateAlloc{};
            const uint64_t usedIdxAtLeast256 = usedIdxBytes > 256ull ? usedIdxBytes : 256ull;
            if (!AllocClScratchItem(*dp, *s, isFast, usedIdxAtLeast256,
                                    static_cast<uint64_t>(v.idxRegion), usedVtxBytes, v.compacted,
                                    static_cast<uint64_t>(v.vertexBytes), immediateAlloc)) {
                g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
                if (g_skipNoVariantLog.Allow()) Diag("warn", "emu: scratch sin hueco para DispatchMesh; draw saltado");
                return fail("scratch_alloc_failed");
            }
            scratchBaseOff = immediateAlloc.baseOffset;
        }
        const uint64_t scratchItemVa = scratchRootVA + scratchBaseOff;
        D3D12_RESOURCE_STATES scratchState = s->emuScratchState;
        const bool needRsOrArgs = !s->emuActive || s->emuBoundComputeRs != e->computeRs ||
                                  s->emuBoundGfxRs != e->gfxRs || s->emuBoundArgsVer != s->stateVer;
        const bool needComputeRs = !s->emuActive || s->emuBoundComputeRs != e->computeRs;
        const bool needGfxRs = !s->emuActive || s->emuBoundGfxRs != e->gfxRs;
        const bool needScratch = !s->emuActive || s->emuBoundScratchVA != scratchItemVa;
        const bool needTopo = !s->emuActive || !s->emuBoundTopoTri;
        const bool needIb = !s->emuActive || s->emuBoundScratchVA != scratchItemVa ||
                            s->emuBoundIbSize != v.idxRegion ||
                            s->emuBoundIbFmt != static_cast<uint32_t>(ibFmt);
        std::vector<std::pair<UINT, uint64_t>> shrinkVas;
        if (needRsOrArgs && e->gfxCbvShrink && !e->gfxCbvShrink->empty()) {
            const auto vas = UploadShrinkCbPlan(*dp, *s, ops, s->gfx, e->gfxParamMap.get(),
                                                *e->gfxCbvShrink);
            if (!vas.has_value()) return fail("cbv_shrink_failed");
            shrinkVas = std::move(*vas);
        }
        track::SetEmuActive(*s, true);
        s->compute_state_dirty = true;
        s->graphics_state_dirty = true;
        if (needComputeRs) {
            ops.setComputeRootSignature(cl, e->computeRs);
            TraceRsEvent(cl, "emu_cs_rs", false, e->computeRs);
            s->emuBoundComputeRs = e->computeRs;
            s->emuBoundOffValid = false;
            s->emuBoundCmpArgs.clear();
        }
        if (needRsOrArgs) {
            BindRootArgsImpl(cl, ops, s->gfx, false, e->computeParamMap.get(), nullptr, nullptr,
                             &s->emuBoundCmpArgs);
        }
        if (needComputeRs || needScratch) {
            ops.setComputeRootUnorderedAccessView(cl, static_cast<UINT>(e->emuUav), scratchItemVa);
        }
        if (needGfxRs) {
            ops.setGraphicsRootSignature(cl, e->gfxRs);
            TraceRsEvent(cl, "emu_gfx_rs", true, e->gfxRs);
            s->emuBoundGfxRs = e->gfxRs;
            s->emuBoundOffValid = false;
            s->emuBoundGfxArgs.clear();
        }
        if (needRsOrArgs) {
            BindRootArgsImpl(cl, ops, s->gfx, true, e->gfxParamMap.get(), e->gfxCbvShrink.get(),
                             &shrinkVas, &s->emuBoundGfxArgs);
            s->emuBoundArgsVer = s->stateVer;
        }
        if (needGfxRs || needScratch) {
            ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuSrv), scratchItemVa);
        }
        if (needScratch) {
            s->emuBoundScratchVA = scratchItemVa;
        }
        if (e->isLine) {
            ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_LINELIST);
            s->emuBoundTopoTri = false;
        } else if (needTopo) {
            ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            s->emuBoundTopoTri = true;
        }
        // El conversor escribe cada chunk en el bloque local de indices desde
        // scratchItemVa (group ids locales 0..n-1); chunk_group_base = 0 siempre.
        // Hito 5B/7: FAST R16 (direct o compacted) usa indices de 16 bits.
        if (needIb) {
            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = scratchItemVa;
            ibv.SizeInBytes = v.idxRegion;
            ibv.Format = ibFmt;
            ops.iasetIndexBuffer(cl, &ibv);
            s->emuBoundIbSize = v.idxRegion;
            s->emuBoundIbFmt = static_cast<uint32_t>(ibFmt);
        }

        bool drawOmitted = false;
        const size_t acceptedSlots = static_cast<size_t>(acceptedChunks);
        // Reanuda desde el chunk no emitido por la fusion (`chunkIdx`) usando el
        // mismo mapeo lineal que ella: nunca reinicia en 0 ni re-emite chunks.
        while (chunkIdx < acceptedSlots && static_cast<uint64_t>(chunkIdx) < totalChunks && !drawOmitted) {
                    ChunkCoord cc{};
                    if (!ChunkCoordsAt(chunkIdx, x, y, z, cx, cy, cz, &cc)) {
                        drawOmitted = true;
                        break;
                    }
                    const UINT ox = cc.ox;
                    const UINT oy = cc.oy;
                    const UINT oz = cc.oz;
                    const UINT nx = cc.nx;
                    const UINT ny = cc.ny;
                    const UINT nz = cc.nz;
                    const UINT off6[6] = {ox, oy, oz, nx, ny, nz};
                    const uint32_t slot = s->emuUploadSlots[oldSlotCount + chunkIdx].slot;
                    ++chunkIdx;
                    UINT* slotDst = UploadSlotPtr(*dp, slot);
                    WriteUploadDimsSlot(slotDst, off6, nx, ny, nz);
                    const uint64_t slotVa = UploadSlotVa(*dp, slot);
                    const D3D12_GPU_VIRTUAL_ADDRESS dimsVA = slotVa + kUploadDimsOffset;
                    const uint64_t offVa = slotVa;

                    if (e->hasAs) {
                        // Hito 7 Fase 3: AS_CS -> UAV barrier -> copy 12B dispatchArgs
                        // a asDispatchArgBuf -> MS_CS indirecto -> kScratchRead -> DrawIndexed indirecto.
                        if (scratchState != D3D12_RESOURCE_STATE_COPY_DEST) {
                            const D3D12_RESOURCE_BARRIER tb =
                                MakeTransition(scratchRes, scratchState, D3D12_RESOURCE_STATE_COPY_DEST);
                            ops.resourceBarrier(cl, 1, &tb);
                            scratchState = D3D12_RESOURCE_STATE_COPY_DEST;

                        }
                        ops.copyBufferRegion(cl, scratchRes, mh::dxil::kAsHeaderOffset, dp->zeroBlob.Get(), 0, 32);
                        ops.copyBufferRegion(cl, scratchRes, kDrawArgsOffset, dp->zeroBlob.Get(), 0, 4);
                        {
                            const D3D12_RESOURCE_BARRIER tb = MakeTransition(
                                scratchRes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                            ops.resourceBarrier(cl, 1, &tb);
                            scratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

                        }
                        const UINT asOff[6] = {e->offIsCbv ? ox : 0u, e->offIsCbv ? oy : 0u,
                                               e->offIsCbv ? oz : 0u, e->offIsCbv ? nx : 0u,
                                               e->offIsCbv ? ny : 0u, e->offIsCbv ? nz : 0u};
                        const bool needZeroOff = !s->emuBoundOffValid ||
                                                 std::memcmp(s->emuBoundOff, asOff, sizeof(asOff)) != 0;
                        ops.setPipelineState(cl, e->asCsPso.Get());
                        ops.setComputeRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsCompute), dimsVA);
                        if (needZeroOff) {
                            (void)BindComputeOffImpl(cl, ops, static_cast<UINT>(e->emuOffCompute), asOff, offVa,
                                                     e->offIsCbv);
                            s->emuBoundOffValid = true;
                            std::memcpy(s->emuBoundOff, asOff, sizeof(asOff));
                        }
                        ops.dispatch(cl, nx, ny, nz);
                        {
                            D3D12_RESOURCE_BARRIER bars[2]{};
                            UINT nb = 0;
                            bars[nb++] = MakeTransition(scratchRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                        D3D12_RESOURCE_STATE_COPY_SOURCE);
                            if (dp->asDispatchArgState != D3D12_RESOURCE_STATE_COPY_DEST) {
                                bars[nb++] = MakeTransition(dp->asDispatchArgBuf.Get(), dp->asDispatchArgState,
                                                            D3D12_RESOURCE_STATE_COPY_DEST);
                            }
                            ops.resourceBarrier(cl, nb, bars);
                            scratchState = D3D12_RESOURCE_STATE_COPY_SOURCE;

                            dp->asDispatchArgState = D3D12_RESOURCE_STATE_COPY_DEST;
                        }
                        ops.copyBufferRegion(cl, dp->asDispatchArgBuf.Get(), 0, scratchRes,
                                             mh::dxil::kAsDispatchArgsOffset, 12);
                        {
                            D3D12_RESOURCE_BARRIER bars[2]{};
                            bars[0] = MakeTransition(scratchRes, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                            bars[1] = MakeTransition(dp->asDispatchArgBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                     D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                            ops.resourceBarrier(cl, 2, bars);
                            scratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

                            dp->asDispatchArgState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                        }
                        ops.setPipelineState(cl, v.cs.Get());
                        ops.setComputeRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsCompute), dimsVA);
                        ops.executeIndirect(cl, dp->dispatchSig.Get(), 1, dp->asDispatchArgBuf.Get(), 0, nullptr, 0);
                        {
                            const D3D12_RESOURCE_BARRIER tb = MakeTransition(
                                scratchRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kScratchRead);
                            ops.resourceBarrier(cl, 1, &tb);
                            scratchState = kScratchRead;

                        }
                        ops.setPipelineState(cl, v.gfx.Get());
                        ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsGfx), dimsVA);
                        if (needZeroOff) {
                            (void)BindGraphicsOffImpl(cl, ops, static_cast<UINT>(e->emuOffGfx), asOff, offVa,
                                                      e->offIsCbv);
                            s->emuBoundOffValid = true;
                            std::memcpy(s->emuBoundOff, asOff, sizeof(asOff));
                        }
                        ops.executeIndirect(cl, dp->drawIndexedSig.Get(), 1, scratchRes, kDrawArgsOffset, nullptr,
                                            0);
                        continue;
                    }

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
                    ProfSampleRef prof{};
                    const bool profOn = BeginProfSample(*dp, ops, prof);
                    if (profOn) EmitProfTimestamp(ops, cl, prof, 0u);
                    ops.setPipelineState(cl, v.cs.Get());
                    ops.setComputeRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsCompute), dimsVA);
                    const UINT off[6] = {ox, oy, oz, nx, ny, nz};
                    const bool needOff = !s->emuBoundOffValid ||
                                         std::memcmp(s->emuBoundOff, off, sizeof(off)) != 0;
                    if (needOff) {
                        (void)BindComputeOffImpl(cl, ops, static_cast<UINT>(e->emuOffCompute), off, offVa,
                                                 e->offIsCbv);
                    }
                    ops.dispatch(cl, nx, ny, nz);
                    if (profOn) EmitProfTimestamp(ops, cl, prof, 1u);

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
                    if (profOn) EmitProfTimestamp(ops, cl, prof, 2u);

                    // (e) gfx PSO + emu args/offset + draw (RS/args/SRV/IB/topo hoist)
                    ops.setPipelineState(cl, v.gfx.Get());
                    ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsGfx), dimsVA);
                    if (needOff) {
                        (void)BindGraphicsOffImpl(cl, ops, static_cast<UINT>(e->emuOffGfx), off, offVa,
                                                  e->offIsCbv);
                        s->emuBoundOffValid = true;
                        std::memcpy(s->emuBoundOff, off, sizeof(off));
                    }
                    const uint64_t groups = static_cast<uint64_t>(nx) * ny * nz;
                    if (v.compacted) {
                        // Hito 5B: el CS escribio por grupo g_local el
                        // DrawIndexedInstanced en kDrawArgsOffset + g_local*20
                        // relativo a la base del item scratch de esta CL.
                        // chunkGroups = grupos del chunk (<= maxGroups <= 3264).
                        ops.executeIndirect(cl, dp->drawIndexedSig.Get(), static_cast<UINT>(groups), scratchRes,
                                            scratchBaseOff + kDrawArgsOffset, nullptr, 0);
                    } else {
                        const uint64_t drawCount = groups * v.maxPrims * vertsPerPrim;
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
                    if (profOn) FinishProfSample(ops, cl, *s, prof, nx, ny, nz, false);
        }

        // (f) Hito 7 Fase 1: restore perezoso (FlushEmuStateIfActive se ejecuta
        // antes del siguiente draw/dispatch/executeIndirect no-mesh del juego).
        s->emuScratchState = scratchState;
        if (drawOmitted) return fail("chunk_overflow");
        g_emulatedDispatches.fetch_add(1, std::memory_order_relaxed);
        if (outReason) *outReason = "none";
        return true;
    } catch (...) {
        g_skippedDispatches.fetch_add(1, std::memory_order_relaxed);
        if (g_skipNoPsoLog.Allow()) Diag("warn", "emu: excepcion en DispatchMesh; draw saltado");
        return fail("panic");
    }
}

bool HandleDispatchMesh(ID3D12GraphicsCommandList6* self, UINT x, UINT y, UINT z, const EmuClOps& ops) noexcept {
    return HandleDispatchMeshReason(self, x, y, z, ops, nullptr);
}

// ---------------------------------------------------------------------------
// Hito 6 (Objetivo 1): helpers de ExecuteIndirect(DISPATCH_MESH)
// ---------------------------------------------------------------------------
bool QueryHeapType(ID3D12Resource* res, D3D12_HEAP_TYPE* outType) noexcept {
    if (!res || !outType) return false;
    try {
        D3D12_HEAP_PROPERTIES hp{};
        if (FAILED(res->GetHeapProperties(&hp, nullptr))) return false;
        *outType = hp.Type;
        return true;
    } catch (...) {
        return false;
    }
}

bool EnsureNormBuffer(EmuDevice& d, const EmuClOps& ops) {
    if (d.normBufOk && d.normBuf && d.normVA) return true;
    if (!d.dev || !ops.createBuffer) return false;
    if (!d.normBuf) {
        ID3D12Resource* raw = nullptr;
        const HRESULT hr = ops.createBuffer(d.dev.Get(), D3D12_HEAP_TYPE_DEFAULT, kIndirectNormBytes,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_COMMON, &raw);
        d.normBuf.Attach(raw);
        if (FAILED(hr) || !d.normBuf) {
            d.normBuf.Reset();
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
            if (g_countPrepFailLog.Allow())
                Diag("warn", std::string("emu: buffer normalizado de count fallo hr=") + hrb);
            return false;
        }
        d.normBuf->SetName(L"mesh_hybrid indirect norm");
        d.normVA = d.normBuf->GetGPUVirtualAddress();
        d.normState = D3D12_RESOURCE_STATE_COMMON;
    }
    d.normBufOk = (static_cast<bool>(d.normBuf) && d.normVA != 0);
    return d.normBufOk;
}

bool EnsureDrawRecBuffer(EmuDevice& d, const EmuClOps& ops) {
    if (d.drawRecBufOk && d.drawRecBuf && d.drawRecVA) return true;
    if (!d.dev || !ops.createBuffer) return false;
    if (!d.drawRecBuf) {
        ID3D12Resource* raw = nullptr;
        const HRESULT hr = ops.createBuffer(d.dev.Get(), D3D12_HEAP_TYPE_DEFAULT, kIndirectDrawRecBytes,
                                            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, &raw);
        d.drawRecBuf.Attach(raw);
        if (FAILED(hr) || !d.drawRecBuf) {
            d.drawRecBuf.Reset();
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
            if (g_countPrepFailLog.Allow())
                Diag("warn", std::string("emu: buffer draw-record combinado fallo hr=") + hrb);
            return false;
        }
        d.drawRecBuf->SetName(L"mesh_hybrid indirect draw record");
        d.drawRecVA = d.drawRecBuf->GetGPUVirtualAddress();
        d.drawRecState = D3D12_RESOURCE_STATE_COMMON;
    }
    d.drawRecBufOk = (static_cast<bool>(d.drawRecBuf) && d.drawRecVA != 0);
    return d.drawRecBufOk;
}

// Compila (DXC COM, una vez por dispositivo) el compute shader del pre-pass de
// pCountBuffer:
//   - lee count = min(pCountBuffer[0], MaxCommandCount) en GPU
//   - copia los registros k < count de pArgumentBuffer a normBuf
//   - pone a cero los registros k >= count (no-op seguro)
// Se ejecuta en chunks de hasta 65535 grupos (kIndirectCountThreads hilos por
// grupo), sin Map/readback ni bloqueo CPU, valido para count en cualquier heap.
bool EnsureCountPrepass(EmuDevice& d, const EmuClOps& ops) {
    if (d.countPrepTried) return d.countPrepOk;
    d.countPrepTried = true;
#if defined(MESH_HYBRID_WITH_DXIL) && defined(MESH_HYBRID_WITH_DXC)
    try {
        if (!d.dev || !ops.createComputePso || !ops.createRootSignature || !ops.createBuffer) {
            if (g_countPrepFailLog.Allow())
                Diag("warn", "emu: count pre-pass sin ops/createComputePso; pCountBuffer omitido fail-safe");
            return false;
        }
        PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize = nullptr;
        {
            std::shared_lock<std::shared_mutex> lk(g_apiMu);
            serialize = g_serializeVRS;
        }
        if (!serialize) {
            if (g_countPrepFailLog.Allow())
                Diag("warn", "emu: count pre-pass sin serialize API; pCountBuffer omitido fail-safe");
            return false;
        }
        D3D12_ROOT_PARAMETER1 params[4]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[2].Descriptor = {1, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[3].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC1 rd{};
        rd.NumParameters = 4;
        rd.pParameters = params;
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        std::vector<uint8_t> rsBlob;
        std::string rsErr;
        if (!SerializeDesc1(serialize, rd, rsBlob, &rsErr)) {
            if (g_countPrepFailLog.Allow())
                Diag("warn", "emu: count pre-pass root sig serialize fallo: " + rsErr);
            return false;
        }
        ID3D12RootSignature* rawRs = nullptr;
        HRESULT hr = ops.createRootSignature(d.dev.Get(), 0, rsBlob.data(), rsBlob.size(), IID_PPV_ARGS(&rawRs));
        d.countPrepRs.Attach(rawRs);
        if (FAILED(hr) || !d.countPrepRs) {
            d.countPrepRs.Reset();
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
            if (g_countPrepFailLog.Allow())
                Diag("warn", std::string("emu: count pre-pass root sig fallo hr=") + hrb);
            return false;
        }
        static const char kCountPrepSrc[] = R"HLSL(
cbuffer Params : register(b0) {
    uint gMaxCount;
    uint gBase;
    uint gStride;
    uint gPad;
};
ByteAddressBuffer gArgs : register(t0);
ByteAddressBuffer gCount : register(t1);
RWByteAddressBuffer gOut : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint k = gBase + tid.x;
    if (k >= gMaxCount) return;
    uint count = gCount.Load(0);
    if (count > gMaxCount) count = gMaxCount;
    uint dst = k * gStride;
    if (k < count) {
        uint src = k * gStride;
        for (uint b = 0; b < gStride; b += 4)
            gOut.Store(dst + b, gArgs.Load(src + b));
    } else {
        for (uint b = 0; b < gStride; b += 4)
            gOut.Store(dst + b, 0u);
    }
}
)HLSL";
        std::vector<uint8_t> csBytes;
        std::string err;
        const std::int32_t chr = mh::dxil::dxc::CompileHlsl(std::string(kCountPrepSrc), L"cs_6_0", &csBytes, &err);
        if (chr != 0 || csBytes.empty()) {
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(chr)));
            if (g_countPrepFailLog.Allow())
                Diag("warn", std::string("emu: count pre-pass CompileHlsl fallo hr=") + hrb + " " + err);
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = d.countPrepRs.Get();
        cd.CS.pShaderBytecode = csBytes.data();
        cd.CS.BytecodeLength = csBytes.size();
        ID3D12PipelineState* rawPso = nullptr;
        hr = ops.createComputePso(d.dev.Get(), &cd, IID_PPV_ARGS(&rawPso));
        d.countPrepPso.Attach(rawPso);
        if (FAILED(hr) || !d.countPrepPso) {
            d.countPrepPso.Reset();
            char hrb[24];
            std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
            Diag("warn", std::string("emu: count pre-pass PSO rechazado hr=") + hrb);
            // Regla AGENTS.md 5: shader/PSO rechazado -> logs/failed con HRESULT y hash.
            mh::PsoFailureContext ctx;
            ctx.reason = "count_prepass_pso_failed";
            mh::QueuePsoFailure(mh::Sha256Hex(csBytes.data(), csBytes.size()), std::string(), std::string(),
                                static_cast<int32_t>(hr), "CreateComputePipelineState(count_prepass)", &ctx);
            return false;
        }
        d.countPrepOk = true;
        return true;
    } catch (...) {
        if (g_countPrepFailLog.Allow()) Diag("warn", "emu: excepcion en EnsureCountPrepass");
        return false;
    }
#else
    (void)ops;
    if (g_countPrepFailLog.Allow())
        Diag("warn", "emu: count pre-pass sin DXC (MESH_HYBRID_WITH_DXC); pCountBuffer omitido fail-safe");
    return false;
#endif
}

// Firma interna cacheada con los argumentos prefijo de la firma del juego y
// DISPATCH (CS) o DRAW_INDEXED (draw) al final. pRootSignature debe ser la
// variante emu (computeRs/gfxRs) con los mismos indices de parametros que la
// root signature del juego. ByteStride = prefixBytes + tamano del comando.
ID3D12CommandSignature* GetOrCreateInternalSignature(EmuDevice& d, ID3D12Device* dev, const EmuClOps& ops,
                                                     const void* gameSig, const CommandSignatureLayout& layout,
                                                     ID3D12RootSignature* rootSig,
                                                     D3D12_INDIRECT_ARGUMENT_TYPE commandType,
                                                     uint32_t commandBytes) {
    if (!dev || !ops.createCommandSignature || !rootSig || !gameSig) return nullptr;
    uint32_t stride = 0;
    if (!ValidateInternalSignatureLayout(layout, static_cast<uint32_t>(commandType), commandBytes, &stride))
        return nullptr;
    const uint64_t fingerprint =
        InternalSigLayoutFingerprint(layout, static_cast<uint32_t>(commandType), commandBytes);
    const InternalSigKey key{static_cast<const void*>(rootSig), gameSig,
                             static_cast<uint32_t>(commandType), commandBytes, fingerprint};
    auto it = d.internalSigs.find(key);
    if (it != d.internalSigs.end()) return it->second.Get();
    if (d.internalSigs.size() >= 4096) return nullptr;
    try {
        std::vector<D3D12_INDIRECT_ARGUMENT_DESC> descs;
        descs.reserve(layout.prefixArgs.size() + 1);
        for (const IndirectPrefixArg& p : layout.prefixArgs) {
            D3D12_INDIRECT_ARGUMENT_DESC dd{};
            switch (static_cast<IndirectArgType>(p.type)) {
            case IndirectArgType::kRootConstant:
                dd.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
                dd.Constant.RootParameterIndex = p.rootParamIndex;
                dd.Constant.DestOffsetIn32BitValues = p.destOffsetDwords;
                dd.Constant.Num32BitValuesToSet = p.numDwords;
                break;
            case IndirectArgType::kConstantBufferView:
                dd.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
                dd.ConstantBufferView.RootParameterIndex = p.rootParamIndex;
                break;
            case IndirectArgType::kShaderResourceView:
                dd.Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
                dd.ShaderResourceView.RootParameterIndex = p.rootParamIndex;
                break;
            case IndirectArgType::kUnorderedAccessView:
                dd.Type = D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
                dd.UnorderedAccessView.RootParameterIndex = p.rootParamIndex;
                break;
            default:
                return nullptr;
            }
            descs.push_back(dd);
        }
        D3D12_INDIRECT_ARGUMENT_DESC cmd{};
        cmd.Type = commandType;
        descs.push_back(cmd);
        D3D12_COMMAND_SIGNATURE_DESC csd{};
        csd.ByteStride = stride;
        csd.NumArgumentDescs = static_cast<UINT>(descs.size());
        csd.pArgumentDescs = descs.data();
        csd.NodeMask = 0;
        ID3D12CommandSignature* created = nullptr;
        const HRESULT hr = ops.createCommandSignature(dev, &csd, rootSig, IID_PPV_ARGS(&created));
        if (FAILED(hr)) {
            // Nunca leer `created` en fallo (el puntero de salida no es valido).
            if (g_indirectSkipLog.Allow()) {
                char hrb[24];
                std::snprintf(hrb, sizeof hrb, "0x%08x", static_cast<unsigned>(static_cast<uint32_t>(hr)));
                Diag("warn", std::string("emu: CreateCommandSignature interna con prefijos fallo hr=") + hrb +
                                 " args=" + std::to_string(descs.size()));
            }
            return nullptr;
        }
        if (!created) return nullptr;
        try {
            auto ins = d.internalSigs.try_emplace(key);
            ins.first->second.Attach(created);
            return created;
        } catch (...) {
            // B1 (Hito 6): si try_emplace/Attach lanza (p.ej. bad_alloc), liberar
            // la firma recien creada antes de propagar al catch externo.
            created->Release();
            throw;
        }
    } catch (...) {
        return nullptr;
    }
}

bool HandleExecuteIndirectMeshReason(ID3D12GraphicsCommandList6* self, void* sig, UINT maxCount,
                                     ID3D12Resource* args, UINT64 argsOff, ID3D12Resource* countBuf,
                                     UINT64 countOff, const EmuClOps& ops, const char** outReason) noexcept {
    auto skip = [outReason](const char* why) -> bool {
        g_skippedIndirect.fetch_add(1, std::memory_order_relaxed);
        g_indirectSkipCount.fetch_add(1, std::memory_order_relaxed);
        if (outReason) *outReason = why ? why : "unspecified";
        if (g_indirectSkipLog.Allow()) {
            Diag("warn", std::string("emu: ExecuteIndirect(DISPATCH_MESH) omitido (") + (why ? why : "?") +
                             "); draw saltado");
        }
        return false;
    };
    if (outReason) *outReason = "none";
    try {
        if (!self) return skip("self nulo");
        CommandSignatureLayout layout;
        const void* sigRoot = nullptr;
        if (!GetMeshCommandSignatureInfo(sig, &layout, &sigRoot)) return skip("firma no mesh");
        // MaxCommandCount == 0: ExecuteIndirect no ejecuta nada (no-op GPU puro).
        if (maxCount == 0) return true;
        if (const char* layoutWhy = ValidateIndirectLayout(layout, maxCount)) {
            return skip(layoutWhy);
        }
        if (!args) return skip("argument buffer nulo");
        if ((argsOff & 3ull) != 0) return skip("ArgumentBufferOffset no alineado a 4");
        const D3D12_RESOURCE_DESC argsDesc = args->GetDesc();
        if (argsDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return skip("argument buffer no es buffer");
        const IndirectBatchRange batchRange =
            ComputeIndirectBatchRange(argsOff, maxCount, layout.byteStride, argsDesc.Width);
        if (!batchRange.ok) return skip("argument buffer rango invalido");
        const uint64_t argsVA0 = static_cast<uint64_t>(args->GetGPUVirtualAddress());
        if (argsVA0 == 0) return skip("argument buffer sin GPU VA");
        D3D12_HEAP_TYPE argsHeap{};
        if (!QueryHeapType(args, &argsHeap)) return skip("argument buffer heap desconocido");
        if (argsHeap == D3D12_HEAP_TYPE_READBACK) return skip("argument buffer en readback heap");

        uint64_t countVA0 = 0;
        D3D12_HEAP_TYPE countHeap{};
        if (countBuf) {
            if ((countOff & 3ull) != 0) return skip("CountBufferOffset no alineado a 4");
            const D3D12_RESOURCE_DESC cd = countBuf->GetDesc();
            if (cd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return skip("count buffer no es buffer");
            if (countOff > UINT64_MAX - 4ull || countOff + 4ull > cd.Width)
                return skip("count buffer rango invalido");
            countVA0 = static_cast<uint64_t>(countBuf->GetGPUVirtualAddress());
            if (countVA0 == 0) return skip("count buffer sin GPU VA");
            if (!QueryHeapType(countBuf, &countHeap)) return skip("count buffer heap desconocido");
            if (countHeap == D3D12_HEAP_TYPE_READBACK) return skip("count buffer en readback heap");
            if (!ops.dispatch || !ops.createComputePso || !ops.createRootSignature || !ops.createBuffer)
                return skip("EmuClOps incompleto (count pre-pass)");
        }

        if (!ops.resourceBarrier || !ops.setPipelineState || !ops.setComputeRootSignature ||
            !ops.setGraphicsRootSignature || !ops.setComputeRootDescriptorTable ||
            !ops.setGraphicsRootDescriptorTable || !ops.setComputeRoot32BitConstants ||
            !ops.setGraphicsRoot32BitConstants || !ops.setComputeRootConstantBufferView ||
            !ops.setGraphicsRootConstantBufferView || !ops.setComputeRootShaderResourceView ||
            !ops.setGraphicsRootShaderResourceView || !ops.setComputeRootUnorderedAccessView ||
            !ops.setGraphicsRootUnorderedAccessView || !ops.iasetIndexBuffer || !ops.iasetPrimitiveTopology ||
            !ops.executeIndirect || !ops.copyBufferRegion) {
            return skip("EmuClOps incompleto");
        }

        std::shared_ptr<track::ClState> s = track::GetClState(self);
        if (!s) return skip("sin ClState");
        const uint64_t psoGenNow = g_emuPsoGen.load(std::memory_order_acquire);
        EmuPso* e = GetCachedEmuPsoForCl(*s);
        if (!e) return skip("PSO no emulado");
        const int32_t emuIndices[6] = {e->emuUav, e->emuSrv, e->emuArgsGfx, e->emuArgsCompute, e->emuOffGfx,
                                       e->emuOffCompute};
        if (!IndirectPsoReady(e->rejected, s->gfx.rs, e->gameRs, e->computeRs, e->gfxRs, emuIndices,
                              e->fast.available, e->fallback.available)) {
            return skip("PSO degradado/sin variante o root signature no coincide");
        }
        if (e->offIsCbv && (!ops.setComputeRootConstantBufferView || !ops.setGraphicsRootConstantBufferView))
            return skip("off_is_cbv sin setters CBV");
        if (e->gfxCbvShrink && !e->gfxCbvShrink->empty() && !ops.setGraphicsRootConstantBufferView)
            return skip("gfx_cbv_shrink sin setter CBV");
        if (sigRoot && sigRoot != static_cast<const void*>(e->gameRs))
            return skip("root signature de firma no coincide con el PSO");

        // Hito 6: argumentos prefijo (root constants/CBV/SRV/UAV) requieren que
        // la firma apunte a la misma root signature del juego y que cada
        // argumento sea compatible con el tipo del root parameter.
        const bool hasPrefix = layout.hasPrefixArgs;
        if (hasPrefix) {
            if (!sigRoot || sigRoot != static_cast<const void*>(e->gameRs))
                return skip("firma con prefijos sin pRootSignature coincidente");
            if (!e->rsInfo) return skip("sin layout de root signature para prefijos");
            std::vector<RootParamSigInfo> pinfo;
            pinfo.reserve(e->rsInfo->params.size());
            for (const RsParamLayout& pl : e->rsInfo->params) {
                RootParamSigInfo rp;
                rp.type = pl.type;
                rp.numDwords = pl.numDwords;
                pinfo.push_back(rp);
            }
            const char* vr = ValidatePrefixArgsAgainstRootParams(
                layout, pinfo.empty() ? nullptr : pinfo.data(), static_cast<uint32_t>(pinfo.size()));
            if (std::strcmp(vr, "ok") != 0) return skip("prefijos incompatibles con root signature");
        }

        EmuDevice* dp = static_cast<EmuDevice*>(s->emuDeviceCached);
        if (!dp) {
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
            dp = d.get();
            s->emuDeviceCached = dp;
        }
        std::unique_lock<AdaptiveMutex> recordLock(dp->recordMu);
        if (dp->multiQueueDisabled.load(std::memory_order_acquire)) {
            WarnMultiQueueOnce(*dp);
            return skip("multi-cola deshabilitado");
        }
        // Preservar orden estricto antes de ExecuteIndirect bajo el mismo
        // recordMu (una sola adquisicion, paridad Rust engine.rs).
        if (!s->pendingDispatches.empty()) {
            FlushPendingDispatchesLocked(static_cast<ID3D12GraphicsCommandList*>(self), *s, *dp, ops);
        }

        VariantSelection sel;
        GetCachedVariantSelection(*s, *e, psoGenNow, false, sel);
        // Hito 6: FALLBACK perezoso (mismo criterio que DispatchMesh).
        if ((sel.choice != VariantChoice::kFast || !e->fast.available) && !e->fallback.available &&
            e->deferredFallback) {
            EmuDeviceOps devOps;
            devOps.createComputePso = ops.createComputePso;
            devOps.createGfxPso = ops.createGfxPso;
            if (EnsureFallbackVariant(*e, devOps)) {
                GetCachedVariantSelection(*s, *e, psoGenNow, true, sel);
            }
        }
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
        } else if (!sel.indexEvidence && !e->autoFast && g_indexEvidenceLog.Allow()) {
            Diag("warn", "emu: sin evidencia de index_size/UVI por-draw (root constants b1[0]); no se promociona FAST");
        }
        if (sel.choice == VariantChoice::kNone) return skip("sin variante FAST/FALLBACK valida");
        // Hito 6: FAST compacted escribe multiples records DRAW_INDEXED por
        // grupo; no admite prefijos root por comando sin corromper args. Se
        // degrada fail-safe a FALLBACK legacy non-compacted (R32) y se loguea.
        const bool useFbForPrefix =
            hasPrefix && sel.choice == VariantChoice::kFast && e->fast.compacted;
        if (useFbForPrefix && !e->fallback.available && e->deferredFallback) {
            EmuDeviceOps devOps;
            devOps.createComputePso = ops.createComputePso;
            devOps.createGfxPso = ops.createGfxPso;
            (void)EnsureFallbackVariant(*e, devOps);
        }
        const VariantInfo* vp =
            (useFbForPrefix || sel.choice == VariantChoice::kFallback) ? &e->fallback : &e->fast;
        if (!vp->available || (useFbForPrefix && (vp->compacted || vp->indexR16)))
            return skip("variante seleccionada invalida");
        if (!vp->cs || !vp->gfx || vp->maxGroups == 0 || vp->maxPrims == 0)
            return skip("variante seleccionada incompleta");
        if (useFbForPrefix && g_indirectCompactedPrefixLog.Allow()) {
            Diag("warn", "emu: ExecuteIndirect(DISPATCH_MESH) FAST compacted incompatible con prefijos; "
                         "degradado a FALLBACK legacy non-compacted");
        }
        const VariantInfo& v = *vp;
        if (!dp->scratch || dp->scratchVA == 0 || !dp->zeroBlob || dp->zeroVA == 0 ||
            dp->indirectMarkerVA == 0 || !dp->dispatchSig || !dp->drawIndexedSig) {
            return skip("recursos emu/command signatures internas no disponibles");
        }
        if (e->hasAs && (!e->asCsPso || !dp->asDispatchArgBuf)) return skip("variante AS+MS incompleta");
        if (countBuf) {
            uint64_t normBytes = 0;
            if (!IndirectNormRange(maxCount, layout.byteStride, kIndirectNormBytes, &normBytes))
                return skip("registros exceden buffer normalizado");
            if (!EnsureNormBuffer(*dp, ops) || !EnsureCountPrepass(*dp, ops))
                return skip("norm buffer / count prepass no disponible");
            if (!dp->normBuf || dp->normVA == 0 || !dp->countPrepRs || !dp->countPrepPso || !ops.dispatch)
                return skip("count prepass incompleto");
        }
        if (hasPrefix) {
            if (!ops.createCommandSignature) return skip("sin createCommandSignature para prefijos");
            if (static_cast<uint64_t>(layout.prefixBytes) + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) >
                kIndirectDrawRecBytes)
                return skip("prefijo excede buffer draw-record");
            if (!EnsureDrawRecBuffer(*dp, ops)) return skip("buffer draw-record combinado no disponible");
            if (!dp->drawRecBuf) return skip("draw_rec_buf no disponible");
        }

        // Firmas internas: simple sin prefijos usa las del dispositivo
        // ({DISPATCH} stride 12 / {DRAW_INDEXED} stride 20). Con prefijos se
        // crean/cachean firmas internas con los mismos root args + comando.
        ID3D12CommandSignature* csSig = dp->dispatchSig.Get();
        ID3D12CommandSignature* prefixDrawSig = nullptr;
        if (hasPrefix) {
            csSig = GetOrCreateInternalSignature(*dp, dp->dev.Get(), ops, sig, layout, e->computeRs,
                                                 D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, 12);
            if (!csSig) return skip("firma interna CS con prefijos no disponible");
            if (!v.compacted) {
                prefixDrawSig = GetOrCreateInternalSignature(*dp, dp->dev.Get(), ops, sig, layout, e->gfxRs,
                                                             D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, 20);
                if (!prefixDrawSig) return skip("firma interna draw con prefijos no disponible");
            }
        }

        // R5/M1: el indirecto no usa dims CPU-side del upload ring, pero reserva
        // 1 slot para que ExecuteCommandLists asocie fence a la submission y
        // OnClReset libere los no enviados.
        s->emuDevice = dp->key;
        {
            std::lock_guard<std::mutex> ulk(dp->uploadMu);
            const uint64_t reserved = ReserveUploadSlotsLocked(*dp, *s, 1ull, ops);
            if (reserved != 1ull) return skip("upload ring sin slot para estado ExecuteIndirect");
        }

        ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(self);
        ID3D12Resource* scratchRes = dp->scratch.Get();
        const D3D12_GPU_VIRTUAL_ADDRESS scratchRootVA = dp->scratchVA;

        // ------------------------------------------------------------------
        // Pre-pass GPU de pCountBuffer (sin bloqueo CPU ni Map):
        // normBuf[k] = rawArgs[k] para k < min(count, maxCount), ceros para
        // k >= min(count, maxCount). El compute shader lee count/args como
        // root SRVs; en heaps default/custom se transiciona desde
        // INDIRECT_ARGUMENT (estado con el que el juego llega a ExecuteIndirect)
        // a NON_PIXEL_SHADER_RESOURCE y se restaura despues. Upload heap usa
        // GENERIC_READ sin barreras.
        // ------------------------------------------------------------------
        ScopedTransitionRestore argsSrvRestore;
        ScopedTransitionRestore countSrvRestore;
        if (countBuf) {
            track::SetEmuActive(*s, true);
            s->compute_state_dirty = true;
            s->emuBoundComputeRs = nullptr;
            s->emuBoundArgsVer = 0;
            s->emuBoundOffValid = false;
            s->emuBoundCmpArgs.clear();
            s->emuBoundGfxArgs.clear();
            if (!dp->normBuf || !dp->normVA) return skip("normBuf no disponible");
            const bool sameRes = (countBuf == args);
            const bool argsNeeds = (argsHeap != D3D12_HEAP_TYPE_UPLOAD);
            const bool countNeeds = (countHeap != D3D12_HEAP_TYPE_UPLOAD);
            if (argsNeeds) {
                const D3D12_RESOURCE_BARRIER tb =
                    MakeTransition(args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ops.resourceBarrier(cl, 1, &tb);
                argsSrvRestore.Arm(cl, &ops, args, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                   D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            }
            if (countNeeds && !sameRes) {
                const D3D12_RESOURCE_BARRIER tb =
                    MakeTransition(countBuf, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ops.resourceBarrier(cl, 1, &tb);
                countSrvRestore.Arm(cl, &ops, countBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            }
            // M1 (Hito 6): marcar antes de mutar dp->normState y mantener
            // emuNormStateAfter sincronizado en cada transicion; si algo lanza
            // despues, OnClReset/commit deben resincronizar normBuf al estado real.
            s->emuTouchedNorm = true;
            s->emuNormStateAfter = dp->normState;
            if (dp->normState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                const D3D12_RESOURCE_BARRIER tb =
                    MakeTransition(dp->normBuf.Get(), dp->normState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ops.resourceBarrier(cl, 1, &tb);
                dp->normState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                s->emuNormStateAfter = dp->normState;  // M1 (Hito 6)
            } else {
                const D3D12_RESOURCE_BARRIER ub = MakeUavBarrier(dp->normBuf.Get());
                ops.resourceBarrier(cl, 1, &ub);
            }
            ops.setComputeRootSignature(cl, dp->countPrepRs.Get());
            TraceRsEvent(cl, "emu_cs_rs", false, dp->countPrepRs.Get());
            ops.setPipelineState(cl, dp->countPrepPso.Get());
            ops.setComputeRootShaderResourceView(cl, 1, argsVA0 + argsOff);
            ops.setComputeRootShaderResourceView(cl, 2, countVA0 + countOff);
            ops.setComputeRootUnorderedAccessView(cl, 3, dp->normVA);
            for (uint32_t base = 0; base < maxCount;) {
                const uint32_t remaining = maxCount - base;
                const uint32_t groups =
                    CountPrepChunkGroups(remaining, kIndirectCountThreads, kIndirectCountMaxGroups);
                if (groups == 0) break;
                const UINT params[4] = {maxCount, base, layout.byteStride, 0u};
                ops.setComputeRoot32BitConstants(cl, 0, 4, params, 0);
                ops.dispatch(cl, groups, 1, 1);
                uint64_t step = static_cast<uint64_t>(groups) * kIndirectCountThreads;
                if (step > remaining) step = remaining;
                base += static_cast<uint32_t>(step);
                if (base < maxCount) {
                    const D3D12_RESOURCE_BARRIER ub = MakeUavBarrier(dp->normBuf.Get());
                    ops.resourceBarrier(cl, 1, &ub);
                }
            }
            const D3D12_RESOURCE_BARRIER tb =
                MakeTransition(dp->normBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNormReadState);
            ops.resourceBarrier(cl, 1, &tb);
            dp->normState = kNormReadState;
            s->emuNormStateAfter = dp->normState;  // M1 (Hito 6)
            // Restaurar estado del juego de args/count ANTES de continuar la
            // grabacion (nuestro loop lee exclusivamente normBuf).
            argsSrvRestore.RestoreNow();
            countSrvRestore.RestoreNow();
        }

        ID3D12Resource* srcRes = countBuf ? dp->normBuf.Get() : args;
        const D3D12_GPU_VIRTUAL_ADDRESS srcVA = countBuf ? dp->normVA : argsVA0;
        const uint64_t srcBase = countBuf ? 0ull : argsOff;

        // Hotfix v0.10.9 (Bloque 2): aislamiento scratch por CL tambien en
        // ExecuteIndirect (AS exclusivo base 0; resto slot FAST/base FALLBACK).
        const bool eiIsFast = !useFbForPrefix && sel.choice == VariantChoice::kFast;
        uint64_t eiScratchBase = 0ull;
        if (e->hasAs) {
            if (!EnsureClAsOwner(*dp, *s)) return skip("AS scratch exclusivo ocupado por otra CL");
            eiScratchBase = 0ull;
        } else {
            const uint64_t idxElemBytes = v.indexR16 ? 2ull : 4ull;
            const uint64_t groupsBound = v.maxGroups > 0u ? static_cast<uint64_t>(v.maxGroups) : 1ull;
            const uint64_t drawArgsBytes = v.compacted ? SatMulU64(groupsBound, 20ull) : 0ull;
            const uint64_t rawIdx = SatMulU64(
                SatMulU64(SatMulU64(groupsBound, static_cast<uint64_t>(v.maxPrims)),
                          e->isLine ? 2ull : 3ull),
                idxElemBytes);
            const uint64_t rawIdxMax = (std::max)(rawIdx, drawArgsBytes);
            const uint64_t usedIdxBytes =
                rawIdxMax > (~0ull - 255ull) ? ~0ull : ((rawIdxMax + 255ull) & ~255ull);
            uint64_t usedVtxBytes = 0ull;
            if (!eiIsFast && v.maxVerts > 0u && v.vertexBytes > 0u) {
                usedVtxBytes = SatMulU64(
                    SatMulU64(groupsBound, static_cast<uint64_t>(v.maxVerts)),
                    static_cast<uint64_t>(v.vertexBytes));
            }
            ScratchSlotAlloc eiAlloc{};
            const uint64_t usedIdxAtLeast256 = usedIdxBytes > 256ull ? usedIdxBytes : 256ull;
            if (!AllocClScratchItem(*dp, *s, eiIsFast, usedIdxAtLeast256,
                                    static_cast<uint64_t>(v.idxRegion), usedVtxBytes, v.compacted,
                                    static_cast<uint64_t>(v.vertexBytes), eiAlloc)) {
                return skip("scratch_alloc_failed");
            }
            eiScratchBase = eiAlloc.baseOffset;
        }
        const uint64_t scratchItemVa = scratchRootVA + eiScratchBase;
        D3D12_RESOURCE_STATES scratchState = s->emuScratchState;

        // Hito 7 Fase 1: dirty-tracking + lazy restore en ExecuteIndirectMesh.
        const DXGI_FORMAT ibFmt = v.indexR16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
        const bool needRsOrArgs = !s->emuActive || s->emuBoundComputeRs != e->computeRs ||
                                  s->emuBoundGfxRs != e->gfxRs || s->emuBoundArgsVer != s->stateVer;
        const bool needComputeRs = !s->emuActive || s->emuBoundComputeRs != e->computeRs;
        const bool needGfxRs = !s->emuActive || s->emuBoundGfxRs != e->gfxRs;
        const bool needScratch = !s->emuActive || s->emuBoundScratchVA != scratchItemVa;
        const bool needTopo = !s->emuActive || !s->emuBoundTopoTri;
        const bool needIb = !s->emuActive || s->emuBoundScratchVA != scratchItemVa ||
                            s->emuBoundIbSize != v.idxRegion ||
                            s->emuBoundIbFmt != static_cast<uint32_t>(ibFmt);
        std::vector<std::pair<UINT, uint64_t>> shrinkVas;
        if (needRsOrArgs && e->gfxCbvShrink && !e->gfxCbvShrink->empty()) {
            const auto vas = UploadShrinkCbPlan(*dp, *s, ops, s->gfx, e->gfxParamMap.get(),
                                                *e->gfxCbvShrink);
            if (!vas.has_value()) return skip("upload ring sin slot para CBV shrink");
            shrinkVas = std::move(*vas);
        }
        // v0.10.11: transicion combinada del argument buffer aplicada SOLO tras
        // los pasos fallibles (evita filtrar estado en early-returns).
        ScopedTransitionRestore argsReadRestore;
        const std::optional<D3D12_RESOURCE_STATES> argsReadState =
            IndirectArgsReadState(countBuf == nullptr, hasPrefix, argsHeap);
        if (argsReadState.has_value() && *argsReadState != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) {
            const D3D12_RESOURCE_BARRIER tb =
                MakeTransition(args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, *argsReadState);
            ops.resourceBarrier(cl, 1, &tb);
            argsReadRestore.Arm(cl, &ops, args, *argsReadState, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        }
        track::SetEmuActive(*s, true);
        s->compute_state_dirty = true;
        s->graphics_state_dirty = true;
        if (needComputeRs) {
            ops.setComputeRootSignature(cl, e->computeRs);
            TraceRsEvent(cl, "emu_cs_rs", false, e->computeRs);
            s->emuBoundComputeRs = e->computeRs;
            s->emuBoundOffValid = false;
            s->emuBoundCmpArgs.clear();
        }
        if (needRsOrArgs) {
            BindRootArgsImpl(cl, ops, s->gfx, false, e->computeParamMap.get(), nullptr, nullptr,
                             &s->emuBoundCmpArgs);
        }
        if (needComputeRs || needScratch) {
            ops.setComputeRootUnorderedAccessView(cl, static_cast<UINT>(e->emuUav), scratchItemVa);
        }
        if (needGfxRs) {
            ops.setGraphicsRootSignature(cl, e->gfxRs);
            TraceRsEvent(cl, "emu_gfx_rs", true, e->gfxRs);
            s->emuBoundGfxRs = e->gfxRs;
            s->emuBoundOffValid = false;
            s->emuBoundGfxArgs.clear();
        }
        if (needRsOrArgs) {
            BindRootArgsImpl(cl, ops, s->gfx, true, e->gfxParamMap.get(), e->gfxCbvShrink.get(),
                             &shrinkVas, &s->emuBoundGfxArgs);
            s->emuBoundArgsVer = s->stateVer;
        }
        if (needGfxRs || needScratch) {
            ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuSrv), scratchItemVa);
        }
        if (needScratch) {
            s->emuBoundScratchVA = scratchItemVa;
        }
        if (e->isLine) {
            ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_LINELIST);
            s->emuBoundTopoTri = false;
        } else if (needTopo) {
            ops.iasetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            s->emuBoundTopoTri = true;
        }
        if (needIb) {
            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = scratchItemVa;
            ibv.SizeInBytes = v.idxRegion;
            ibv.Format = ibFmt;
            ops.iasetIndexBuffer(cl, &ibv);
            s->emuBoundIbSize = v.idxRegion;
            s->emuBoundIbFmt = static_cast<uint32_t>(ibFmt);
        }
        // M1 (Hito 6): marcar scratch antes de la primera transicion del loop;
        // el estado es POR CL (s->emuScratchState) y termina en kScratchRead.
        const VariantChoice effectiveChoice =
            (vp == &e->fallback) ? VariantChoice::kFallback : sel.choice;
        for (UINT k = 0; k < maxCount; ++k) {
            const uint64_t offk = srcBase + static_cast<uint64_t>(k) * layout.byteStride;
            const D3D12_GPU_VIRTUAL_ADDRESS argsVAk = srcVA + offk;
            // El shader convertido lee dimx/dimy/dimz en offset 0 de su SRV
            // emuArgs: apuntar al campo DISPATCH_MESH del record (meshOffset).
            const D3D12_GPU_VIRTUAL_ADDRESS meshVAk = argsVAk + layout.meshOffset;
            const IndirectVariantBinding bind =
                IndirectFastBinding(eiIsFast, dp->zeroVA, dp->indirectMarkerVA, scratchItemVa, meshVAk);
            const UINT offBind[6] = {bind.off[0], bind.off[1], bind.off[2],
                                     bind.off[3], bind.off[4], bind.off[5]};
            const uint64_t offBindVa = bind.offVa;
            const uint64_t gfxArgsVak = bind.gfxArgsVa;

            // M1/M2 (auditoria): reset GPU-side del DrawIndexed en
            // kDrawArgsOffset y, en compacted, del contador de grupos, antes de
            // cada CS (si x*y*z == 0 el CS no corre y no debe dibujar obsoleto).
            if (scratchState != D3D12_RESOURCE_STATE_COPY_DEST) {
                const D3D12_RESOURCE_BARRIER tb =
                    MakeTransition(scratchRes, scratchState, D3D12_RESOURCE_STATE_COPY_DEST);
                ops.resourceBarrier(cl, 1, &tb);
                scratchState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
            ops.copyBufferRegion(cl, scratchRes, eiScratchBase + kDrawArgsOffset, dp->zeroBlob.Get(), 0, 4);
            if (e->hasAs) {
                ops.copyBufferRegion(cl, scratchRes, eiScratchBase + mh::dxil::kAsHeaderOffset,
                                     dp->zeroBlob.Get(), 0, 32);
            }
            if (v.compacted) {
                ops.copyBufferRegion(cl, scratchRes, eiScratchBase + kIndirectCountOffset,
                                     dp->zeroBlob.Get(), 0, 4);
            }

            // (a) scratch -> UAV; CS via ExecuteIndirect (firma interna con
            // prefijos + DISPATCH si aplica) sobre el record de srcRes.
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
            const bool needZeroOff = !s->emuBoundOffValid ||
                                     std::memcmp(s->emuBoundOff, offBind, sizeof(offBind)) != 0;
            if (e->hasAs) {
                ops.setPipelineState(cl, e->asCsPso.Get());
                ops.setComputeRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsCompute), meshVAk);
                if (needZeroOff) {
                    (void)BindComputeOffImpl(cl, ops, static_cast<UINT>(e->emuOffCompute), offBind, offBindVa,
                                             e->offIsCbv);
                }
                ops.executeIndirect(cl, csSig, 1, srcRes, offk, nullptr, 0);
                {
                    D3D12_RESOURCE_BARRIER bars[2]{};
                    UINT nb = 0;
                    bars[nb++] = MakeTransition(scratchRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COPY_SOURCE);
                    if (dp->asDispatchArgState != D3D12_RESOURCE_STATE_COPY_DEST) {
                        bars[nb++] = MakeTransition(dp->asDispatchArgBuf.Get(), dp->asDispatchArgState,
                                                    D3D12_RESOURCE_STATE_COPY_DEST);
                    }
                    ops.resourceBarrier(cl, nb, bars);
                    scratchState = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    dp->asDispatchArgState = D3D12_RESOURCE_STATE_COPY_DEST;
                }
                ops.copyBufferRegion(cl, dp->asDispatchArgBuf.Get(), 0, scratchRes,
                                     eiScratchBase + mh::dxil::kAsDispatchArgsOffset, 12);
                {
                    D3D12_RESOURCE_BARRIER bars[2]{};
                    bars[0] = MakeTransition(scratchRes, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    bars[1] = MakeTransition(dp->asDispatchArgBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                             D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                    ops.resourceBarrier(cl, 2, bars);
                    scratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    dp->asDispatchArgState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                }
                ops.setPipelineState(cl, v.cs.Get());
                ops.setComputeRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsCompute), meshVAk);
                ops.executeIndirect(cl, dp->dispatchSig.Get(), 1, dp->asDispatchArgBuf.Get(), 0, nullptr, 0);
            } else {
                ops.setPipelineState(cl, v.cs.Get());
                ops.setComputeRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsCompute), meshVAk);
                if (needZeroOff) {
                    (void)BindComputeOffImpl(cl, ops, static_cast<UINT>(e->emuOffCompute), offBind, offBindVa,
                                             e->offIsCbv);
                }
                ops.executeIndirect(cl, csSig, 1, srcRes, offk, nullptr, 0);
            }

            // (b) scratch -> kScratchRead; draw via ExecuteIndirect({DRAW_INDEXED}).
            {
                const D3D12_RESOURCE_BARRIER tb =
                    MakeTransition(scratchRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kScratchRead);
                ops.resourceBarrier(cl, 1, &tb);
                scratchState = kScratchRead;

            }
            ops.setPipelineState(cl, v.gfx.Get());
            ops.setGraphicsRootShaderResourceView(cl, static_cast<UINT>(e->emuArgsGfx), gfxArgsVak);
            if (needZeroOff) {
                (void)BindGraphicsOffImpl(cl, ops, static_cast<UINT>(e->emuOffGfx), offBind, offBindVa,
                                          e->offIsCbv);
                s->emuBoundOffValid = true;
                std::memcpy(s->emuBoundOff, offBind, sizeof(offBind));
            }
            // Con prefijos en la command signature interna, ExecuteIndirect muta
            // los root args de compute/gfx en GPU: invalidar las caches delta
            // CPU-side para el siguiente lote.
            if (hasPrefix) {
                s->emuBoundArgsVer = 0;
                s->emuBoundGfxArgs.clear();
                s->emuBoundCmpArgs.clear();
            }
            if (v.compacted) {
                // Hito 5B: args por grupo en kDrawArgsOffset + count GPU-side
                // (u32 min(total_groups,max_groups)) en kIndirectCountOffset.
                ops.executeIndirect(cl, dp->drawIndexedSig.Get(), static_cast<UINT>(kMaxFastGroups), scratchRes,
                                    eiScratchBase + kDrawArgsOffset, scratchRes,
                                    eiScratchBase + kIndirectCountOffset);
            } else if (hasPrefix) {
                // M1 (Hito 6): marcar antes de mutar dp->drawRecState y mantener
                // emuDrawRecStateAfter sincronizado en cada transicion; si algo
                // lanza despues, OnClReset/commit deben resincronizar drawRecBuf.
                s->emuTouchedDrawRec = true;
                s->emuDrawRecStateAfter = dp->drawRecState;
                // Hito 6: record combinado [prefijos][DRAW_INDEXED] en drawRecBuf.
                // La firma interna con prefijos aplica los root args del juego y
                // dibuja; el count buffer es x del record (offset meshOffset), de
                // modo que un record x==0 no dibuja (misma semantica que el legado).
                if (dp->drawRecState != D3D12_RESOURCE_STATE_COPY_DEST) {
                    const D3D12_RESOURCE_BARRIER tb =
                        MakeTransition(dp->drawRecBuf.Get(), dp->drawRecState, D3D12_RESOURCE_STATE_COPY_DEST);
                    ops.resourceBarrier(cl, 1, &tb);
                    dp->drawRecState = D3D12_RESOURCE_STATE_COPY_DEST;
                    s->emuDrawRecStateAfter = dp->drawRecState;  // M1 (Hito 6)
                }
                ops.copyBufferRegion(cl, dp->drawRecBuf.Get(), 0, srcRes, offk, layout.prefixBytes);
                ops.copyBufferRegion(cl, dp->drawRecBuf.Get(), layout.prefixBytes, scratchRes,
                                     eiScratchBase + kDrawArgsOffset,
                                     static_cast<UINT>(sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)));
                {
                    const D3D12_RESOURCE_BARRIER tb = MakeTransition(dp->drawRecBuf.Get(),
                                                                     D3D12_RESOURCE_STATE_COPY_DEST,
                                                                     D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                    ops.resourceBarrier(cl, 1, &tb);
                    dp->drawRecState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                    s->emuDrawRecStateAfter = dp->drawRecState;  // M1 (Hito 6)
                }
                ops.executeIndirect(cl, prefixDrawSig, 1, dp->drawRecBuf.Get(), 0, srcRes,
                                    offk + layout.meshOffset);
            } else {
                // Patron MeshEmu: el CS dejo un unico DrawIndexed en
                // kDrawArgsOffset; el record del juego (x) es count buffer -> x==0
                // no dibuja, x>=1 dibuja 1 comando.
                ops.executeIndirect(cl, dp->drawIndexedSig.Get(), 1, scratchRes,
                                    eiScratchBase + kDrawArgsOffset, srcRes, offk + layout.meshOffset);
            }
            g_emulatedIndirect.fetch_add(1, std::memory_order_relaxed);
            if (g_indirectEmuLog.Allow()) {
                Diag("info", std::string("ExecuteIndirect(DISPATCH_MESH) emulado k=") + std::to_string(k) +
                                 " variant=" + (effectiveChoice == VariantChoice::kFast ? "FAST" : "FALLBACK") +
                                 " auto_fast=" + (e->autoFast ? "1" : "0") +
                                 " nan_free=" + (e->fast.available && e->fast.nanFree ? "1" : "0") +
                                 " fast_flags=" + Hex32(e->fast.available ? e->fast.flags : 0u) +
                                 " compacted=" + (v.compacted ? "1" : "0") +
                                 " index_r16=" + (v.indexR16 ? "1" : "0") +
                                 " prefix=" + (hasPrefix ? "1" : "0") +
                                 " count_buf=" + (countBuf ? "1" : "0") +
                                 " maxCount=" + std::to_string(maxCount));
            }
        }

        argsReadRestore.RestoreNow();

        // Hotfix v0.10.9 (Bloque 2): cada iteracion termina en kEmuScratchRead.
        s->emuScratchState = scratchState;
        if (outReason) *outReason = "none";
        return true;
    } catch (...) {
        g_skippedIndirect.fetch_add(1, std::memory_order_relaxed);
        g_indirectSkipCount.fetch_add(1, std::memory_order_relaxed);
        if (outReason) *outReason = "panic";
        if (g_indirectSkipLog.Allow())
            Diag("warn", "emu: excepcion en ExecuteIndirect(DISPATCH_MESH); draw saltado");
        return false;
    }
}

bool HandleExecuteIndirectMesh(ID3D12GraphicsCommandList6* self, void* sig, UINT maxCount, ID3D12Resource* args,
                               UINT64 argsOff, ID3D12Resource* countBuf, UINT64 countOff,
                               const EmuClOps& ops) noexcept {
    return HandleExecuteIndirectMeshReason(self, sig, maxCount, args, argsOff, countBuf, countOff, ops, nullptr);
}

#ifdef MESH_HYBRID_TEST_HOOK_API
std::vector<ScratchDebugRange> DebugScratchRanges(ID3D12Device* dev) noexcept {
    std::vector<ScratchDebugRange> out;
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return out;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        DrainScratchOwners(*d);
        for (const ScratchOwner& o : d->scratchOwners) {
            if (o.ranges.IsEmpty()) continue;
            o.ranges.ForEach([&](uint64_t lo, uint64_t hi) {
                if (lo < hi) {
                    ScratchDebugRange dr;
                    dr.clId = o.ownerCl;
                    dr.kind = o.kind;
                    dr.base = o.base;
                    dr.lo = lo;
                    dr.hi = hi;
                    dr.fence = o.fence;
                    out.push_back(dr);
                }
            });
        }
    } catch (...) {
    }
    return out;
}

std::vector<std::pair<uint32_t, uint64_t>> DebugUploadSlots(void* cl) noexcept {
    std::vector<std::pair<uint32_t, uint64_t>> out;
    try {
        auto s = track::FindClState(cl);
        if (!s) return out;
        out.reserve(s->emuUploadSlots.size());
        for (const auto& r : s->emuUploadSlots) out.emplace_back(r.slot, r.reservaId);
    } catch (...) {
    }
    return out;
}
#endif

#ifdef MESH_HYBRID_TEST_HOOK_API
VariantSelectionTest EvaluateVariantSelectionForTest(const track::BindState& gfx,
                                                     const std::vector<RsParamLayout>& rsParams, bool hasEntry,
                                                     uint64_t meshGroupId, uint16_t entryIndexSize,
                                                     uint16_t entryUviSize, bool autoFast, bool fastAvail,
                                                     bool fallbackAvail) noexcept {
    VariantEvalView v{gfx};
    v.rsParams = &rsParams;
    v.hasEntry = hasEntry;
    v.meshGroupId = meshGroupId;
    v.entryIndexSize = entryIndexSize;
    v.entryUviSize = entryUviSize;
    v.autoFast = autoFast;
    v.fastAvail = fastAvail;
    v.fallbackAvail = fallbackAvail;
    VariantSelection sel;
    EvaluateVariantView(v, sel);
    VariantSelectionTest out;
    out.validGroupMatch = sel.validGroupMatch;
    out.indexEvidence = sel.indexEvidence;
    out.inferredIndexSize = sel.inferredIndexSize;
    out.indexMismatch = sel.indexMismatch;
    out.choice = static_cast<int32_t>(sel.choice);
    return out;
}
VariantSelectionTest VariantSelectionCachedForTest(track::ClState& s, uint64_t psoGen,
                                                   const std::vector<RsParamLayout>& rsParams, bool hasEntry,
                                                   uint64_t meshGroupId, uint16_t entryIndexSize,
                                                   uint16_t entryUviSize, bool autoFast, bool fastAvail,
                                                   bool fallbackAvail, bool refresh) noexcept {
    VariantEvalView v{s.gfx};
    v.rsParams = &rsParams;
    v.hasEntry = hasEntry;
    v.meshGroupId = meshGroupId;
    v.entryIndexSize = entryIndexSize;
    v.entryUviSize = entryUviSize;
    v.autoFast = autoFast;
    v.fastAvail = fastAvail;
    v.fallbackAvail = fallbackAvail;
    VariantSelection sel;
    GetCachedVariantSelectionView(s, v, psoGen, refresh, sel);
    VariantSelectionTest out;
    out.validGroupMatch = sel.validGroupMatch;
    out.indexEvidence = sel.indexEvidence;
    out.inferredIndexSize = sel.inferredIndexSize;
    out.indexMismatch = sel.indexMismatch;
    out.choice = static_cast<int32_t>(sel.choice);
    return out;
}
uint64_t DebugScratchTotalBytes(ID3D12Device* dev) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return 0ull;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return d->scratchTotalBytes;
    } catch (...) {
        return 0ull;
    }
}
uint32_t DebugScratchFastSlotCount(ID3D12Device* dev) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return 0u;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return d->scratchFastSlotCount;
    } catch (...) {
        return 0u;
    }
}
uint32_t DebugScratchFusionBatchCap(ID3D12Device* dev) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return 0u;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return d->scratchRingSlots;
    } catch (...) {
        return 0u;
    }
}
std::pair<uint64_t, uint64_t> DebugTopoCacheStats(ID3D12Device* dev) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return {0ull, 0ull};
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return {d->topoCache.hits, d->topoCache.misses};
    } catch (...) {
        return {0ull, 0ull};
    }
}
std::pair<uint64_t, uint64_t> DebugTopoPlanStats(ID3D12Device* dev) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return {0ull, 0ull};
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return {d->topoPlanCalls, d->topoCanAdmitCalls};
    } catch (...) {
        return {0ull, 0ull};
    }
}
uint64_t DebugTopoFenceQueries(ID3D12Device* dev) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return 0ull;
        return d->topoFenceQueries.load(std::memory_order_relaxed);
    } catch (...) {
        return 0ull;
    }
}
void ResetTopoDynamicStateForTest(ID3D12Device* dev) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        d->topoCache.ResetDynamicDetectorForTest();
    } catch (...) {
    }
}

uint32_t DebugUploadRingReservedCount(ID3D12Device* dev) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (!d) return 0u;
        std::lock_guard<std::mutex> ul(d->uploadMu);
        uint32_t n = 0u;
        for (uint64_t v : d->slotPending) {
            if (v == kUploadSlotReserved) ++n;
        }
        return n;
    } catch (...) {
        return 0u;
    }
}

void SetTopoFenceMissingOverrideForTest(ID3D12Device* dev, bool missing) noexcept {
    try {
        auto d = FindEmuDevice(static_cast<void*>(dev));
        if (d) d->topoFenceMissingOverride = missing;
    } catch (...) {
    }
}

bool TopoCacheRouteAllowedForTest(bool cacheEnabled, bool enhancedSeen, bool hasFence) noexcept {
    return TopoCacheRouteAllowed(cacheEnabled, enhancedSeen, hasFence);
}

bool Tier0EnabledForTest() noexcept { return Tier0Enabled(); }

void DebugCreateEmuDeviceForTest(void* key, uint32_t totalSlots) noexcept {
    try {
        if (!key || totalSlots == 0u) return;
        DevState& st = DevS();
        std::lock_guard<std::mutex> lk(st.mu);
        if (st.map.find(key) != st.map.end()) return;
        auto d = std::make_shared<EmuDevice>();
        d->key = key;
        d->slotPending.assign(totalSlots, 0ull);
        d->slotReservaId.assign(totalSlots, 0ull);
        d->reservaIdNext = 0;
        d->cursor = 0;
        d->ok = true;
        st.map.emplace(key, std::move(d));
    } catch (...) {
    }
}

bool DebugReserveUploadSlotsForTest(void* key, void* cl, uint32_t want) noexcept {
    try {
        auto s = track::FindClState(cl);
        if (!s || !key || want == 0u) return false;
        s->emuDevice = key;
        auto d = FindEmuDevice(key);
        if (!d) return false;
        std::lock_guard<std::mutex> ul(d->uploadMu);
        const uint64_t accepted = ReserveUploadRingExisting(
            d->slotPending, d->slotReservaId, d->cursor, d->reservaIdNext, want, 0ull,
            s->emuUploadSlots);
        return accepted == static_cast<uint64_t>(want);
    } catch (...) {
        return false;
    }
}

void DebugDestroyEmuDeviceForTest(void* key) noexcept {
    try {
        if (!key) return;
        DevState& st = DevS();
        std::shared_ptr<EmuDevice> removed;
        {
            std::lock_guard<std::mutex> lk(st.mu);
            auto it = st.map.find(key);
            if (it != st.map.end()) {
                removed = std::move(it->second);
                st.map.erase(it);
            }
        }
        (void)removed;
    } catch (...) {
    }
}

void DebugCreateScratchEmuDeviceForTest(void* key, uint64_t totalScratchBytes,
                                        uint32_t fusionBatchCap) noexcept {
    try {
        if (!key || totalScratchBytes < kScratchItemMaxRel) return;
        DevState& st = DevS();
        std::lock_guard<std::mutex> lk(st.mu);
        if (st.map.find(key) != st.map.end()) return;
        auto d = std::make_shared<EmuDevice>();
        d->key = key;
        d->ok = true;
        d->tried = true;
        d->scratchTotalBytes = totalScratchBytes;
        d->scratchBaseMax = ScratchPoolBaseMax(totalScratchBytes);
        d->scratchFallbackStart = 0ull;
        d->scratchFastSlotCount = ScratchPoolFastSlotCount(totalScratchBytes);
        d->scratchRingSlots = fusionBatchCap ? fusionBatchCap : kScratchFusionBatchCap;
        st.map.emplace(key, std::move(d));
    } catch (...) {
    }
}

void DebugPushScratchOwnerForTest(void* key, uint64_t ownerCl, uint64_t gen, uint8_t kind,
                                  uint64_t base, uint32_t slotStart, uint32_t slotLen,
                                  const ScratchByteRange* ranges, size_t rangeCount,
                                  const ScratchByteRange* trash, size_t trashCount) noexcept {
    try {
        auto d = FindEmuDevice(key);
        if (!d) return;
        ScratchOwner o;
        o.ownerCl = ownerCl;
        o.gen = gen;
        o.kind = kind;
        o.base = base;
        o.fence = 0ull;
        o.slotStart = slotStart;
        o.slotLen = slotLen;
        for (size_t i = 0; i < rangeCount; ++i) {
            if (ranges && ranges[i].lo < ranges[i].hi)
                o.ranges.PushUnique(ranges[i].lo, ranges[i].hi);
        }
        for (size_t i = 0; i < trashCount; ++i) {
            if (trash && trash[i].lo < trash[i].hi) o.trash.PushUnique(trash[i].lo, trash[i].hi);
        }
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        PushScratchOwner(*d, std::move(o));
    } catch (...) {
    }
}

void DebugRemoveScratchOwnersForClForTest(void* key, uint64_t ownerCl) noexcept {
    try {
        auto d = FindEmuDevice(key);
        if (!d) return;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        (void)RemoveScratchOwnersWhere(*d, [ownerCl](const ScratchOwner& o) noexcept {
            return o.ownerCl == ownerCl;
        });
        uint32_t submitted = 0;
        for (const ScratchOwner& o : d->scratchOwners) {
            if (o.fence != 0ull) ++submitted;
        }
        d->scratchSubmittedOwners = submitted;
    } catch (...) {
    }
}

void DebugClearScratchOwnersForTest(void* key) noexcept {
    try {
        auto d = FindEmuDevice(key);
        if (!d) return;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        (void)RemoveScratchOwnersWhere(*d, [](const ScratchOwner&) noexcept { return true; });
        d->scratchSubmittedOwners = 0u;
        d->scratchAsOwnerCount = 0u;
        d->scratchLegacyFallbackOwnerCount = 0u;
    } catch (...) {
    }
}

size_t DebugScratchOwnerCountForTest(void* key) noexcept {
    try {
        auto d = FindEmuDevice(key);
        if (!d) return 0u;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return d->scratchOwners.size();
    } catch (...) {
        return 0u;
    }
}

size_t DebugScratchOwnerRangeCountForTest(void* key, uint64_t ownerCl, uint8_t kind) noexcept {
    try {
        auto d = FindEmuDevice(key);
        if (!d) return 0u;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        for (const ScratchOwner& o : d->scratchOwners) {
            if (o.ownerCl != ownerCl || o.kind != kind) continue;
            size_t n = 0u;
            o.ranges.ForEach([&](uint64_t, uint64_t) { ++n; });
            return n;
        }
        return 0u;
    } catch (...) {
        return 0u;
    }
}

bool DebugAllocClScratchItemForTest(void* devKey, void* cl, bool isFast, uint64_t usedIdx,
                                    uint64_t idxRegion, uint64_t usedVtx, bool compacted,
                                    uint64_t vertexBytes, ScratchSlotAlloc& out) noexcept {
    try {
        out = ScratchSlotAlloc{};
        auto d = FindEmuDevice(devKey);
        if (!d) return false;
        auto s = track::FindClState(cl);
        if (!s) return false;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return AllocClScratchItem(*d, *s, isFast, usedIdx, idxRegion, usedVtx, compacted, vertexBytes,
                                  out);
    } catch (...) {
        return false;
    }
}

bool DebugScratchConflictsOtherForTest(void* devKey, uint64_t ownerCl,
                                       const ScratchSlotAlloc& alloc) noexcept {
    try {
        auto d = FindEmuDevice(devKey);
        if (!d) return false;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return ScratchAllocConflictsOwners(*d, ownerCl, alloc);
    } catch (...) {
        return false;
    }
}

bool DebugScratchConflictsForeignAsForTest(void* devKey, uint64_t ownerCl,
                                           const ScratchSlotAlloc& alloc) noexcept {
    try {
        auto d = FindEmuDevice(devKey);
        if (!d) return false;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return ScratchAllocConflictsForeignAs(*d, ownerCl, alloc);
    } catch (...) {
        return false;
    }
}

bool DebugHasForeignFastConflictOwnerForTest(void* devKey, uint64_t ownerCl) noexcept {
    try {
        auto d = FindEmuDevice(devKey);
        if (!d) return false;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return HasForeignFastConflictOwner(*d, ownerCl);
    } catch (...) {
        return false;
    }
}

bool DebugScratchConflictsLegacyOrForeignForTest(void* devKey, uint64_t ownerCl,
                                                 const ScratchSlotAlloc& alloc) noexcept {
    try {
        auto d = FindEmuDevice(devKey);
        if (!d) return false;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return ScratchAllocConflictsLegacyOrForeign(*d, ownerCl, alloc, ~size_t{0});
    } catch (...) {
        return false;
    }
}

bool DebugScratchExtensionConflictsForTest(void* devKey, uint64_t ownerCl, uint64_t oldEnd,
                                           uint64_t newEnd) noexcept {
    try {
        auto d = FindEmuDevice(devKey);
        if (!d) return false;
        std::lock_guard<AdaptiveMutex> rl(d->recordMu);
        return ScratchExtensionConflictsOwners(*d, ownerCl, ~size_t{0}, oldEnd, newEnd);
    } catch (...) {
        return false;
    }
}

#endif
}  // namespace mh::emu
