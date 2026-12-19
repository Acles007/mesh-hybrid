// scripts/bench_harness.cpp — reproducible single-workload D3D12 mesh benchmark harness.
//
// Renders the MeshEmu test scene (9x9 mesh groups, 256x256 RGBA8 target) directly with
// DispatchMesh in one command list, N times in a row, and measures GPU time per dispatch
// with D3D12 timestamp queries (StartQuery-equivalent EndQuery before the loop, EndQuery
// after). Also reports CPU recording time, CPU wall time (execute+wait), FNV-1a 64 pixel
// hash, covered pixels and the final raw RGBA image.
//
// Usage:
//   bench_harness.exe <d3d12.dll> <gpu|warp> <direct|cold|caps> <frames> <out.rgba>
//
// * <direct> renders the scene N=<frames> times inside one command list (warmup 20
//   dispatches before the timestamp query, outside the measurement).
// * <cold> renders exactly 1 frame without warmup (HARNESS_WARMUP ignored) and reports
//   pso_create_ms, record_ms, first_frame_ms and first_dispatch_gpu_ms.
// * <caps> only creates the device and prints adapter/capability JSON (no pipeline/PSO),
//   useful to record the real GPU MeshShaderTier with System32\d3d12.dll.
//
// Scene size can be overridden with HARNESS_GRID_X / HARNESS_GRID_Y (default 9, 9;
// valid range 1..64). The transform is scaled so the scene fills the 256x256 target.
//
// Shaders are loaded from disk in the current directory:
//   ms_simple.dxil / ms_game.dxil (when HARNESS_MS_GAME is set and not "0") / ps_simple.dxil
// Loaded D3D12 entry points come from the <d3d12.dll> argument (proxy or System32).
// Linked only against d3d12.lib (for types/imports not used at runtime) and dxgi.lib.
//
// Agility SDK: by default the executable exports D3D12SDKVersion/D3D12SDKPath and expects
// <exe dir>\D3D12\D3D12Core.dll (Agility SDK 1.618.3). run_benchmark.ps1 copies it next to
// every harness copy. This exposes SM 6.7 on the test GPU (inbox Windows 10 runtime caps at
// SM 6.5, which rejects MeshEmu v0.3.1's SM 6.6 converted shaders). Compile with
// /DBENCH_NO_AGILITY to omit the exports and use only the inbox runtime.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// Opt into the DirectX 12 Agility SDK that the benchmark places in <exe dir>\D3D12\D3D12Core.dll.
// This mirrors the game/sample (and MeshEmu's own design, which needs SM 6.6 ops on the real
// device): without it the inbox Windows 10 runtime caps this GPU at SM 6.5 and rejects the
// SM 6.6 converted compute shaders emitted by MeshEmu v0.3.1.
#ifndef BENCH_NO_AGILITY
extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = 618;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}
#endif

namespace {

constexpr UINT kW = 256;
constexpr UINT kH = 256;
constexpr UINT kDefaultGX = 9;
constexpr UINT kDefaultGY = 9;
constexpr UINT kMinGrid = 1;
constexpr UINT kMaxGrid = 64;
constexpr UINT kDefaultWarmup = 20;

std::string JsonEscape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(c));
                o += b;
            } else {
                o += static_cast<char>(c);
            }
        }
    }
    return o;
}

std::string WideToUtf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return {};
    std::string s(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), need - 1, nullptr, nullptr);
    return s;
}

bool ReadAllBytes(const char* path, std::vector<uint8_t>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    const long n = ftell(f);
    if (n <= 0) { fclose(f); return false; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
    out.resize(static_cast<size_t>(n));
    const size_t got = fread(out.data(), 1, out.size(), f);
    fclose(f);
    return got == out.size();
}

uint64_t Fnv1a64(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ull;  // 0xcbf29ce484222325
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;  // 0x00000100000001B3
    }
    return h;
}

bool ParseU32(const char* s, UINT& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const unsigned long v = std::strtoul(s, &end, 10);
    if (!end || *end != '\0' || v > 0x7FFFFFFFul) return false;
    out = static_cast<UINT>(v);
    return true;
}

template <typename T>
struct alignas(void*) SubObj {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T inner;
};

struct MeshStream {
    SubObj<ID3D12RootSignature*> rs;
    SubObj<D3D12_SHADER_BYTECODE> ms;
    SubObj<D3D12_SHADER_BYTECODE> ps;
    SubObj<D3D12_RASTERIZER_DESC> rast;
    SubObj<D3D12_BLEND_DESC> blend;
    SubObj<D3D12_DEPTH_STENCIL_DESC> ds;
    SubObj<D3D12_RT_FORMAT_ARRAY> rtv;
    SubObj<DXGI_SAMPLE_DESC> sample;
    SubObj<UINT> mask;
};

#define CHECK_HR(expr)                                                                 \
    do {                                                                               \
        HRESULT _hr = (expr);                                                          \
        if (FAILED(_hr)) {                                                             \
            std::fprintf(stderr, "ERROR: %s failed hr=0x%08X (line %d)\n", #expr,      \
                         static_cast<unsigned>(_hr), __LINE__);                        \
            std::fflush(stderr);                                                       \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

#define CHECK_TRUE(cond, msg)                                                          \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::fprintf(stderr, "ERROR: %s (line %d)\n", (msg), __LINE__);            \
            std::fflush(stderr);                                                       \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

}  // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr,
                     "usage: bench_harness <d3d12.dll> <gpu|warp> <direct|cold|caps> <frames> <out.rgba>\n");
        return 2;
    }
    const std::string d3dPath = argv[1];
    const std::string adapterMode = argv[2];
    const std::string mode = argv[3];
    UINT frames = 0;
    if (!ParseU32(argv[4], frames)) {
        std::fprintf(stderr, "ERROR: invalid frames argument '%s'\n", argv[4]);
        return 2;
    }
    const std::string outPath = (argc >= 6) ? argv[5] : std::string();
    if (adapterMode != "gpu" && adapterMode != "warp") {
        std::fprintf(stderr, "ERROR: adapter must be 'gpu' or 'warp' (got '%s')\n", adapterMode.c_str());
        return 2;
    }
    const bool capsOnly = (mode == "caps");
    const bool coldMode = (mode == "cold");
    if (!capsOnly && !coldMode && mode != "direct") {
        std::fprintf(stderr, "ERROR: mode must be 'direct', 'cold' or 'caps' (got '%s')\n", mode.c_str());
        return 2;
    }
    if (!capsOnly && (frames == 0 || outPath.empty())) {
        std::fprintf(stderr, "ERROR: %s mode requires frames > 0 and an output path\n", mode.c_str());
        return 2;
    }
    const bool warp = (adapterMode == "warp");
    const char* envGame = std::getenv("HARNESS_MS_GAME");
    const bool gameMs = envGame && *envGame && std::strcmp(envGame, "0") != 0;
    auto parseGridEnv = [](const char* name, UINT def, UINT& out) -> bool {
        const char* raw = std::getenv(name);
        if (!raw || !*raw) {
            out = def;
            return true;
        }
        UINT v = 0;
        if (!ParseU32(raw, v) || v < kMinGrid || v > kMaxGrid) {
            std::fprintf(stderr, "ERROR: %s must be an integer in %u..%u (got '%s')\n", name, kMinGrid,
                         kMaxGrid, raw);
            return false;
        }
        out = v;
        return true;
    };
    UINT GX = kDefaultGX;
    UINT GY = kDefaultGY;
    if (!parseGridEnv("HARNESS_GRID_X", kDefaultGX, GX)) return 2;
    if (!parseGridEnv("HARNESS_GRID_Y", kDefaultGY, GY)) return 2;
    const char* envWarm = std::getenv("HARNESS_WARMUP");
    UINT warmup = kDefaultWarmup;
    if (envWarm && *envWarm) {
        UINT v = 0;
        if (ParseU32(envWarm, v)) warmup = v;
    }
    if (coldMode) warmup = 0;  // cold mode measures the very first frame only

    HMODULE d3d = LoadLibraryA(d3dPath.c_str());
    if (!d3d) {
        std::fprintf(stderr, "ERROR: cannot load d3d12 dll '%s' (GetLastError=%lu)\n", d3dPath.c_str(),
                     static_cast<unsigned long>(GetLastError()));
        return 1;
    }
    auto createDevice =
        reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d, "D3D12CreateDevice")));
    auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        reinterpret_cast<void*>(GetProcAddress(d3d, "D3D12SerializeVersionedRootSignature")));
    if (!createDevice || !serialize) {
        std::fprintf(stderr, "ERROR: required D3D12 exports missing from '%s'\n", d3dPath.c_str());
        return 1;
    }

    ComPtr<IDXGIFactory6> fac;
    CHECK_HR(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)));
    ComPtr<IDXGIAdapter1> adapter;
    if (warp) {
        CHECK_HR(fac->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    } else {
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> a;
            const HRESULT hr = fac->EnumAdapters1(i, &a);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            CHECK_HR(hr);
            DXGI_ADAPTER_DESC1 d{};
            CHECK_HR(a->GetDesc1(&d));
            if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                adapter = a;
                break;
            }
        }
        if (!adapter) {
            std::fprintf(stderr, "ERROR: no hardware adapter found\n");
            return 1;
        }
    }
    DXGI_ADAPTER_DESC1 adesc{};
    CHECK_HR(adapter->GetDesc1(&adesc));
    const std::string adapterName = WideToUtf8(adesc.Description);

    ComPtr<ID3D12Device2> dev;
    // WARP exposes native mesh shaders only at feature level 12_2 (MESH visibility root
    // signatures are rejected at 12_0). Hardware runs through the proxies at 12_0, matching
    // MeshEmu's harness.
    const D3D_FEATURE_LEVEL firstFl = warp ? D3D_FEATURE_LEVEL_12_2 : D3D_FEATURE_LEVEL_12_0;
    const D3D_FEATURE_LEVEL secondFl = warp ? D3D_FEATURE_LEVEL_12_0 : D3D_FEATURE_LEVEL_12_2;
    HRESULT hrDev = createDevice(adapter.Get(), firstFl, IID_PPV_ARGS(&dev));
    if (FAILED(hrDev)) {
        std::fprintf(stderr, "WARNING: D3D12CreateDevice(0x%x) failed hr=0x%08X, retrying 0x%x\n",
                     static_cast<unsigned>(firstFl), static_cast<unsigned>(hrDev),
                     static_cast<unsigned>(secondFl));
        dev.Reset();
        hrDev = createDevice(adapter.Get(), secondFl, IID_PPV_ARGS(&dev));
    }
    CHECK_HR(hrDev);

    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7{};
    const HRESULT hrO7 = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7));
    const unsigned meshTier = SUCCEEDED(hrO7) ? static_cast<unsigned>(o7.MeshShaderTier) : 0u;
    D3D12_FEATURE_DATA_SHADER_MODEL smData{};
    smData.HighestShaderModel = D3D_SHADER_MODEL_6_8;
    const HRESULT hrSm = dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &smData, sizeof(smData));
    const unsigned highestSm = SUCCEEDED(hrSm) ? static_cast<unsigned>(smData.HighestShaderModel) : 0u;

    if (capsOnly) {
        std::printf(
            "{\"mode\":\"caps\",\"adapter\":\"%s\",\"adapter_name\":\"%s\","
            "\"MeshShaderTier\":%u,\"HighestShaderModel\":\"0x%x\",\"options7_hr\":\"0x%08X\","
            "\"shader_model_hr\":\"0x%08X\",\"d3d12_dll\":\"%s\",\"grid_x\":%u,\"grid_y\":%u}\n",
            JsonEscape(adapterMode).c_str(), JsonEscape(adapterName).c_str(), meshTier, highestSm,
            static_cast<unsigned>(hrO7), static_cast<unsigned>(hrSm), JsonEscape(d3dPath).c_str(), GX, GY);
        std::fflush(stdout);
        return 0;
    }

    // Load shaders from disk (cwd).
    const char* msFile = gameMs ? "ms_game.dxil" : "ms_simple.dxil";
    const char* psFile = "ps_simple.dxil";
    std::vector<uint8_t> msBytes, psBytes;
    if (!ReadAllBytes(msFile, msBytes)) {
        std::fprintf(stderr, "ERROR: cannot read shader '%s' from current directory\n", msFile);
        return 1;
    }
    if (!ReadAllBytes(psFile, psBytes)) {
        std::fprintf(stderr, "ERROR: cannot read shader '%s' from current directory\n", psFile);
        return 1;
    }

    // Root signature: b0 (5 dwords, xform+groupsX) and b1 (1 dword index_size=4).
    // Both visibility MESH with DENY_* flags like MeshEmu's harness. b1[0]=4 is the
    // per-draw index_size/UVI evidence required by mesh-hybrid to promote to FAST.
    D3D12_ROOT_PARAMETER1 params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 5};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_MESH;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {1, 0, 1};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_MESH;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd = {};
    rsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rsd.Desc_1_1.NumParameters = 2;
    rsd.Desc_1_1.pParameters = params;
    rsd.Desc_1_1.NumStaticSamplers = 0;
    rsd.Desc_1_1.pStaticSamplers = nullptr;
    rsd.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                         D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                         D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                         D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
                         D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS;
    ComPtr<ID3DBlob> rsBlob, rsErr;
    CHECK_HR(serialize(&rsd, &rsBlob, &rsErr));
    ComPtr<ID3D12RootSignature> rs;
    CHECK_HR(dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)));

    MeshStream s = {};
    s.rs = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs.Get()};
    s.ms = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, {msBytes.data(), msBytes.size()}};
    s.ps = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {psBytes.data(), psBytes.size()}};
    s.rast.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
    s.rast.inner = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, 0, 0.f, 0.f, TRUE, FALSE, FALSE, 0,
                    D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
    s.blend.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND;
    s.blend.inner.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    s.ds.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL;
    s.rtv.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    s.rtv.inner.NumRenderTargets = 1;
    s.rtv.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    s.sample = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, {1, 0}};
    s.mask = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, 0xffffffffu};
    D3D12_PIPELINE_STATE_STREAM_DESC sd = {sizeof(s), &s};
    ComPtr<ID3D12PipelineState> pso;
    const auto tpso0 = std::chrono::steady_clock::now();
    CHECK_HR(dev->CreatePipelineState(&sd, IID_PPV_ARGS(&pso)));
    const auto tpso1 = std::chrono::steady_clock::now();
    const double psoCreateMs = std::chrono::duration<double, std::milli>(tpso1 - tpso0).count();
    {
        const HRESULT dr = dev->GetDeviceRemovedReason();
        if (FAILED(dr)) {
            std::fprintf(stderr, "ERROR: device removed after CreatePipelineState hr=0x%08X\n",
                         static_cast<unsigned>(dr));
            return 1;
        }
    }

    // Render target + readback.
    D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                              0,
                              kW,
                              kH,
                              1,
                              1,
                              DXGI_FORMAT_R8G8B8A8_UNORM,
                              {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN,
                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_CLEAR_VALUE cv = {DXGI_FORMAT_R8G8B8A8_UNORM, {0, 0, 0, 1}};
    ComPtr<ID3D12Resource> rt, readback, queryReadback;
    CHECK_HR(dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                          IID_PPV_ARGS(&rt)));
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER,
                              0,
                              static_cast<UINT64>(kW) * kH * 4,
                              1,
                              1,
                              1,
                              DXGI_FORMAT_UNKNOWN,
                              {1, 0},
                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                              D3D12_RESOURCE_FLAG_NONE};
    CHECK_HR(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&readback)));
    D3D12_RESOURCE_DESC qbd = bd;
    qbd.Width = 64;
    CHECK_HR(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &qbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&queryReadback)));

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    CHECK_HR(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

    D3D12_QUERY_HEAP_DESC qhd = {};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = 2;
    qhd.NodeMask = 0;
    ComPtr<ID3D12QueryHeap> queryHeap;
    CHECK_HR(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&queryHeap)));

    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12CommandQueue> q;
    CHECK_HR(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
    UINT64 tsFreq = 0;
    const HRESULT hrFreq = q->GetTimestampFrequency(&tsFreq);
    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
    ComPtr<ID3D12GraphicsCommandList6> cl;
    CHECK_HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));
    ComPtr<ID3D12Fence> fence;
    CHECK_HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE ev = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    CHECK_TRUE(ev != nullptr, "CreateEvent failed");

    // Recording starts with the first command of the frame (cold mode reports this as record_ms).
    const auto trec0 = std::chrono::steady_clock::now();
    float clear[4] = {0, 0, 0, 1};
    cl->ClearRenderTargetView(rtv, clear, 0, nullptr);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
    D3D12_RECT sc = {0, 0, static_cast<LONG>(kW), static_cast<LONG>(kH)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->SetGraphicsRootSignature(rs.Get());
    cl->SetPipelineState(pso.Get());
    struct {
        float xform[4];
        UINT groupsX;
    } cb = {{1.8f / (7.0f * static_cast<float>(GX)), -1.8f / (7.0f * static_cast<float>(GY)), -0.9f, 0.9f},
            GX};
    cl->SetGraphicsRoot32BitConstants(0, 5, &cb, 0);
    UINT indexSize = 4;
    cl->SetGraphicsRoot32BitConstants(1, 1, &indexSize, 0);

    const UINT measuredFrames = coldMode ? 1u : frames;
    auto t0 = std::chrono::steady_clock::now();
    auto t1 = t0;
    if (coldMode) {
        // Timestamp window around the single DispatchMesh of the first frame.
        cl->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        t0 = std::chrono::steady_clock::now();
        cl->DispatchMesh(GX, GY, 1);
        t1 = std::chrono::steady_clock::now();
        cl->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    } else {
        // Warmup dispatches outside the timestamp window.
        for (UINT i = 0; i < warmup; ++i) cl->DispatchMesh(GX, GY, 1);

        // D3D12 StartQuery equivalent is EndQuery(TIMESTAMP, 0).
        cl->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        t0 = std::chrono::steady_clock::now();
        for (UINT i = 0; i < frames; ++i) cl->DispatchMesh(GX, GY, 1);
        t1 = std::chrono::steady_clock::now();
        cl->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    }

    cl->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, queryReadback.Get(), 0);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = rt.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, 1, kW * 4}};
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = rt.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    CHECK_HR(cl->Close());
    const auto trec1 = std::chrono::steady_clock::now();
    const double recordMs = std::chrono::duration<double, std::milli>(trec1 - trec0).count();

    const auto tw0 = std::chrono::steady_clock::now();
    ID3D12CommandList* lists[] = {cl.Get()};
    q->ExecuteCommandLists(1, lists);
    CHECK_HR(q->Signal(fence.Get(), 1));
    CHECK_HR(fence->SetEventOnCompletion(1, ev));
    const DWORD wait = WaitForSingleObject(ev, 120000);
    if (wait != WAIT_OBJECT_0) {
        std::fprintf(stderr, "ERROR: GPU wait failed (wait=%lu, lastError=%lu)\n", static_cast<unsigned long>(wait),
                     static_cast<unsigned long>(GetLastError()));
        return 1;
    }
    const auto tw1 = std::chrono::steady_clock::now();
    CloseHandle(ev);

    const HRESULT dr = dev->GetDeviceRemovedReason();
    if (FAILED(dr)) {
        std::fprintf(stderr, "ERROR: device removed hr=0x%08X\n", static_cast<unsigned>(dr));
        return 1;
    }

    void* qpx = nullptr;
    CHECK_HR(queryReadback->Map(0, nullptr, &qpx));
    const uint64_t tq0 = static_cast<const uint64_t*>(qpx)[0];
    const uint64_t tq1 = static_cast<const uint64_t*>(qpx)[1];
    queryReadback->Unmap(0, nullptr);

    void* px = nullptr;
    CHECK_HR(readback->Map(0, nullptr, &px));
    const size_t kPixels = static_cast<size_t>(kW) * kH;
    const size_t kBytes = kPixels * 4;
    const uint64_t pixelHash = Fnv1a64(static_cast<const uint8_t*>(px), kBytes);
    UINT covered = 0;
    const UINT* px32 = static_cast<const UINT*>(px);
    for (size_t i = 0; i < kPixels; ++i) covered += (px32[i] != 0xff000000u);

    if (!outPath.empty()) {
        FILE* f = nullptr;
        if (fopen_s(&f, outPath.c_str(), "wb") != 0 || !f) {
            std::fprintf(stderr, "ERROR: cannot open output '%s'\n", outPath.c_str());
            readback->Unmap(0, nullptr);
            return 1;
        }
        const size_t wr = fwrite(px, 1, kBytes, f);
        fclose(f);
        readback->Unmap(0, nullptr);
        if (wr != kBytes) {
            std::fprintf(stderr, "ERROR: short write to '%s'\n", outPath.c_str());
            return 1;
        }
    } else {
        readback->Unmap(0, nullptr);
    }

    const double gpuMsTotal = (SUCCEEDED(hrFreq) && tsFreq != 0)
                                  ? static_cast<double>(tq1 - tq0) * 1000.0 / static_cast<double>(tsFreq)
                                  : 0.0;
    const double gpuUsPerDispatch = measuredFrames ? gpuMsTotal * 1000.0 / static_cast<double>(measuredFrames) : 0.0;
    const double cpuMsTotal = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double cpuUsPerDispatch = measuredFrames ? cpuMsTotal * 1000.0 / static_cast<double>(measuredFrames) : 0.0;
    const double wallMsTotal = std::chrono::duration<double, std::milli>(tw1 - tw0).count();

    if (coldMode) {
        const double firstDispatchGpuMs = gpuMsTotal;
        std::printf(
            "{\"mode\":\"cold\",\"adapter\":\"%s\",\"adapter_name\":\"%s\",\"MeshShaderTier\":%u,"
            "\"HighestShaderModel\":\"0x%x\",\"grid_x\":%u,\"grid_y\":%u,"
            "\"d3d12_dll\":\"%s\",\"shader\":\"%s\",\"ps_shader\":\"%s\",\"dispatches\":%u,\"warmup\":%u,"
            "\"timestamp_freq\":%llu,\"timestamp_start\":%llu,\"timestamp_end\":%llu,"
            "\"pso_create_ms\":%.6f,\"record_ms\":%.6f,\"first_frame_ms\":%.6f,"
            "\"first_dispatch_gpu_ms\":%.6f,"
            "\"gpu_ms_total\":%.6f,\"gpu_us_per_dispatch\":%.6f,\"gpu_ms_per_dispatch\":%.6f,"
            "\"cpu_ms_total\":%.6f,\"cpu_us_per_dispatch\":%.6f,\"wall_ms_total\":%.6f,"
            "\"pixel_hash\":\"0x%016llx\",\"covered_pixels\":%u,\"pixels_total\":%zu,"
            "\"out\":\"%s\"}\n",
            JsonEscape(adapterMode).c_str(), JsonEscape(adapterName).c_str(), meshTier, highestSm, GX, GY,
            JsonEscape(d3dPath).c_str(), JsonEscape(msFile).c_str(), JsonEscape(psFile).c_str(), measuredFrames,
            warmup, static_cast<unsigned long long>(tsFreq), static_cast<unsigned long long>(tq0),
            static_cast<unsigned long long>(tq1), psoCreateMs, recordMs, wallMsTotal, firstDispatchGpuMs,
            gpuMsTotal, gpuUsPerDispatch, gpuUsPerDispatch / 1000.0, cpuMsTotal, cpuUsPerDispatch, wallMsTotal,
            static_cast<unsigned long long>(pixelHash), covered, kPixels, JsonEscape(outPath).c_str());
    } else {
        std::printf(
            "{\"mode\":\"direct\",\"adapter\":\"%s\",\"adapter_name\":\"%s\",\"MeshShaderTier\":%u,"
            "\"HighestShaderModel\":\"0x%x\",\"grid_x\":%u,\"grid_y\":%u,"
            "\"d3d12_dll\":\"%s\",\"shader\":\"%s\",\"ps_shader\":\"%s\",\"dispatches\":%u,\"warmup\":%u,"
            "\"timestamp_freq\":%llu,\"timestamp_start\":%llu,\"timestamp_end\":%llu,"
            "\"gpu_ms_total\":%.6f,\"gpu_us_per_dispatch\":%.6f,\"gpu_ms_per_dispatch\":%.6f,"
            "\"cpu_ms_total\":%.6f,\"cpu_us_per_dispatch\":%.6f,\"wall_ms_total\":%.6f,"
            "\"pixel_hash\":\"0x%016llx\",\"covered_pixels\":%u,\"pixels_total\":%zu,"
            "\"out\":\"%s\"}\n",
            JsonEscape(adapterMode).c_str(), JsonEscape(adapterName).c_str(), meshTier, highestSm, GX, GY,
            JsonEscape(d3dPath).c_str(), JsonEscape(msFile).c_str(), JsonEscape(psFile).c_str(), frames, warmup,
            static_cast<unsigned long long>(tsFreq), static_cast<unsigned long long>(tq0),
            static_cast<unsigned long long>(tq1), gpuMsTotal, gpuUsPerDispatch, gpuUsPerDispatch / 1000.0,
            cpuMsTotal, cpuUsPerDispatch, wallMsTotal, static_cast<unsigned long long>(pixelHash), covered,
            kPixels, JsonEscape(outPath).c_str());
    }
    std::fflush(stdout);
    return 0;
}
