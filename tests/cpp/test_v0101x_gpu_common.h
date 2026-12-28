// Helpers GPU reales con D3D12 Debug Layer (v0.10.14..v0.10.16).
// Shaders/fixtures sinteticos; sin rutas locales ni dependencias externas.
#pragma once

#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "../../src/dxil/dxc_com.h"
#include "../../src/dxil/llvm_ir.h"
#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/log.h"
#include "../../src/proxy/ms_meta.h"
#include "../../src/proxy/stream.h"
#include "../../src/proxy/topo_cache.h"
#include "../../src/proxy/track.h"

namespace mh::v01015gpu {

using Microsoft::WRL::ComPtr;

inline int g_failures = 0;

inline void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL gpu_v0101x: %s\n", what);
        ++g_failures;
    }
}
inline void CheckS(bool cond, const std::string& what) { Check(cond, what.c_str()); }

constexpr UINT kRtSize = 8;
constexpr UINT kReadbackRowPitch = 256;
constexpr UINT64 kReadbackBytes = static_cast<UINT64>(kReadbackRowPitch) * kRtSize;

inline HRESULT WrapCreateComputePso(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d,
                                    REFIID riid, void** out) {
    if (!dev || !d || !out) return E_POINTER;
    return dev->CreateComputePipelineState(d, riid, out);
}
inline HRESULT WrapCreateGfxPso(ID3D12Device2* dev2, const D3D12_PIPELINE_STATE_STREAM_DESC* d,
                                REFIID riid, void** out) {
    if (!dev2 || !d || !out) return E_POINTER;
    return dev2->CreatePipelineState(d, riid, out);
}
inline HRESULT WrapCreateBuffer(ID3D12Device* dev, D3D12_HEAP_TYPE heap, UINT64 size,
                                D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                ID3D12Resource** out) {
    if (!dev || !out) return E_POINTER;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                        IID_PPV_ARGS(out));
}
inline HRESULT WrapCreateRootSignature(ID3D12Device* dev, UINT nodeMask, const void* blob,
                                       SIZE_T len, REFIID riid, void** out) {
    if (!dev || !blob || !out) return E_POINTER;
    return dev->CreateRootSignature(nodeMask, blob, len, riid, out);
}
inline HRESULT WrapCreateCommandSignature(ID3D12Device* dev,
                                          const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                          ID3D12RootSignature* rootSig, REFIID riid, void** out) {
    if (!dev || !desc || !out) return E_POINTER;
    return dev->CreateCommandSignature(desc, rootSig, riid, out);
}
inline void STDMETHODCALLTYPE WrapResourceBarrier(ID3D12GraphicsCommandList* cl, UINT n,
                                                  const D3D12_RESOURCE_BARRIER* b) {
    cl->ResourceBarrier(n, b);
}
inline void STDMETHODCALLTYPE WrapSetPipelineState(ID3D12GraphicsCommandList* cl,
                                                   ID3D12PipelineState* pso) {
    cl->SetPipelineState(pso);
}
inline void STDMETHODCALLTYPE WrapSetComputeRs(ID3D12GraphicsCommandList* cl,
                                               ID3D12RootSignature* rs) {
    cl->SetComputeRootSignature(rs);
}
inline void STDMETHODCALLTYPE WrapSetGraphicsRs(ID3D12GraphicsCommandList* cl,
                                                ID3D12RootSignature* rs) {
    cl->SetGraphicsRootSignature(rs);
}
inline void STDMETHODCALLTYPE WrapSetComputeTable(ID3D12GraphicsCommandList* cl, UINT idx,
                                                  D3D12_GPU_DESCRIPTOR_HANDLE h) {
    cl->SetComputeRootDescriptorTable(idx, h);
}
inline void STDMETHODCALLTYPE WrapSetGraphicsTable(ID3D12GraphicsCommandList* cl, UINT idx,
                                                   D3D12_GPU_DESCRIPTOR_HANDLE h) {
    cl->SetGraphicsRootDescriptorTable(idx, h);
}
inline void STDMETHODCALLTYPE WrapSetComputeConsts(ID3D12GraphicsCommandList* cl, UINT idx, UINT num,
                                                   const void* data, UINT off) {
    cl->SetComputeRoot32BitConstants(idx, num, data, off);
}
inline void STDMETHODCALLTYPE WrapSetGraphicsConsts(ID3D12GraphicsCommandList* cl, UINT idx, UINT num,
                                                    const void* data, UINT off) {
    cl->SetGraphicsRoot32BitConstants(idx, num, data, off);
}
inline void STDMETHODCALLTYPE WrapSetComputeCbv(ID3D12GraphicsCommandList* cl, UINT idx,
                                                D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootConstantBufferView(idx, va);
}
inline void STDMETHODCALLTYPE WrapSetGraphicsCbv(ID3D12GraphicsCommandList* cl, UINT idx,
                                                 D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootConstantBufferView(idx, va);
}
inline void STDMETHODCALLTYPE WrapSetComputeSrv(ID3D12GraphicsCommandList* cl, UINT idx,
                                                D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootShaderResourceView(idx, va);
}
inline void STDMETHODCALLTYPE WrapSetGraphicsSrv(ID3D12GraphicsCommandList* cl, UINT idx,
                                                 D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootShaderResourceView(idx, va);
}
inline void STDMETHODCALLTYPE WrapSetComputeUav(ID3D12GraphicsCommandList* cl, UINT idx,
                                                D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootUnorderedAccessView(idx, va);
}
inline void STDMETHODCALLTYPE WrapSetGraphicsUav(ID3D12GraphicsCommandList* cl, UINT idx,
                                                 D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootUnorderedAccessView(idx, va);
}
inline void STDMETHODCALLTYPE WrapIaIndexBuffer(ID3D12GraphicsCommandList* cl,
                                                const D3D12_INDEX_BUFFER_VIEW* v) {
    cl->IASetIndexBuffer(v);
}
inline void STDMETHODCALLTYPE WrapIaTopology(ID3D12GraphicsCommandList* cl,
                                             D3D12_PRIMITIVE_TOPOLOGY topo) {
    cl->IASetPrimitiveTopology(topo);
}
inline void STDMETHODCALLTYPE WrapDispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z) {
    cl->Dispatch(x, y, z);
}
inline void STDMETHODCALLTYPE WrapDrawInstanced(ID3D12GraphicsCommandList* cl, UINT v, UINT i,
                                                UINT sv, UINT si) {
    cl->DrawInstanced(v, i, sv, si);
}
inline void STDMETHODCALLTYPE WrapDrawIndexedInstanced(ID3D12GraphicsCommandList* cl, UINT ic,
                                                       UINT ii, UINT si, INT bv, UINT sinst) {
    cl->DrawIndexedInstanced(ic, ii, si, bv, sinst);
}
inline void STDMETHODCALLTYPE WrapExecuteIndirect(ID3D12GraphicsCommandList* cl,
                                                  ID3D12CommandSignature* sig, UINT maxCount,
                                                  ID3D12Resource* args, UINT64 argsOff,
                                                  ID3D12Resource* cnt, UINT64 cntOff) {
    cl->ExecuteIndirect(sig, maxCount, args, argsOff, cnt, cntOff);
}
inline void STDMETHODCALLTYPE WrapCopyBufferRegion(ID3D12GraphicsCommandList* cl,
                                                   ID3D12Resource* dst, UINT64 dstOff,
                                                   ID3D12Resource* src, UINT64 srcOff, UINT64 n) {
    cl->CopyBufferRegion(dst, dstOff, src, srcOff, n);
}

inline mh::emu::EmuDeviceOps DeviceOps() {
    mh::emu::EmuDeviceOps o{};
    o.createComputePso = &WrapCreateComputePso;
    o.createGfxPso = &WrapCreateGfxPso;
    o.createBuffer = &WrapCreateBuffer;
    o.createRootSignature = &WrapCreateRootSignature;
    o.createCommandSignature = &WrapCreateCommandSignature;
    return o;
}

inline mh::emu::EmuClOps ClOps() {
    mh::emu::EmuClOps o{};
    o.resourceBarrier = &WrapResourceBarrier;
    o.setPipelineState = &WrapSetPipelineState;
    o.setComputeRootSignature = &WrapSetComputeRs;
    o.setGraphicsRootSignature = &WrapSetGraphicsRs;
    o.setComputeRootDescriptorTable = &WrapSetComputeTable;
    o.setGraphicsRootDescriptorTable = &WrapSetGraphicsTable;
    o.setComputeRoot32BitConstants = &WrapSetComputeConsts;
    o.setGraphicsRoot32BitConstants = &WrapSetGraphicsConsts;
    o.setComputeRootConstantBufferView = &WrapSetComputeCbv;
    o.setGraphicsRootConstantBufferView = &WrapSetGraphicsCbv;
    o.setComputeRootShaderResourceView = &WrapSetComputeSrv;
    o.setGraphicsRootShaderResourceView = &WrapSetGraphicsSrv;
    o.setComputeRootUnorderedAccessView = &WrapSetComputeUav;
    o.setGraphicsRootUnorderedAccessView = &WrapSetGraphicsUav;
    o.iasetIndexBuffer = &WrapIaIndexBuffer;
    o.iasetPrimitiveTopology = &WrapIaTopology;
    o.dispatch = &WrapDispatch;
    o.drawInstanced = &WrapDrawInstanced;
    o.drawIndexedInstanced = &WrapDrawIndexedInstanced;
    o.executeIndirect = &WrapExecuteIndirect;
    o.copyBufferRegion = &WrapCopyBufferRegion;
    o.createBuffer = &WrapCreateBuffer;
    o.createCommandSignature = &WrapCreateCommandSignature;
    o.createComputePso = &WrapCreateComputePso;
    o.createGfxPso = &WrapCreateGfxPso;
    o.createRootSignature = &WrapCreateRootSignature;
    return o;
}template <typename T>
inline void AppendSub(std::vector<char>& out, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type,
                      const T& val) {
    const size_t total = mh::SubObjSizeOf<T>();
    const size_t base = out.size();
    out.resize(base + total, 0);
    mh::SubObj<T> s{};
    s.type = type;
    s.inner = val;
    static_assert(sizeof(s) <= mh::SubObjSizeOf<T>(), "SubObj no cabe en tamano alineado");
    std::memcpy(out.data() + base, &s, sizeof(s));
}

inline D3D12_RASTERIZER_DESC DefaultRasterizer() {
    D3D12_RASTERIZER_DESC r{};
    r.FillMode = D3D12_FILL_MODE_SOLID;
    r.CullMode = D3D12_CULL_MODE_BACK;
    r.FrontCounterClockwise = FALSE;
    r.DepthBias = 0;
    r.DepthBiasClamp = 0.0f;
    r.SlopeScaledDepthBias = 0.0f;
    r.DepthClipEnable = TRUE;
    r.MultisampleEnable = FALSE;
    r.AntialiasedLineEnable = FALSE;
    r.ForcedSampleCount = 0;
    r.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    return r;
}

inline D3D12_BLEND_DESC DefaultBlend() {
    D3D12_BLEND_DESC b{};
    b.AlphaToCoverageEnable = FALSE;
    b.IndependentBlendEnable = FALSE;
    for (auto& rt : b.RenderTarget) {
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = 0;
    }
    b.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    return b;
}

inline D3D12_DEPTH_STENCIL_DESC MakeDepthStencil(bool enable, D3D12_DEPTH_WRITE_MASK writeMask,
                                                D3D12_COMPARISON_FUNC func) {
    D3D12_DEPTH_STENCIL_DESC d{};
    d.DepthEnable = enable ? TRUE : FALSE;
    d.DepthWriteMask = writeMask;
    d.DepthFunc = func;
    d.StencilEnable = FALSE;
    d.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    d.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    for (auto* face : {&d.FrontFace, &d.BackFace}) {
        face->StencilFailOp = D3D12_STENCIL_OP_KEEP;
        face->StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        face->StencilPassOp = D3D12_STENCIL_OP_KEEP;
        face->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
    return d;
}

inline D3D12_DEPTH_STENCIL_DESC DefaultDepthDisabled() {
    return MakeDepthStencil(false, D3D12_DEPTH_WRITE_MASK_ZERO, D3D12_COMPARISON_FUNC_LESS_EQUAL);
}

inline D3D12_RT_FORMAT_ARRAY DefaultRtFormats() {
    D3D12_RT_FORMAT_ARRAY rtf{};
    rtf.NumRenderTargets = 1;
    rtf.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    return rtf;
}

inline bool CompileHlsl(const char* src, const wchar_t* target, std::vector<uint8_t>& out,
                        std::string& err) {
    out.clear();
    err.clear();
    return mh::dxil::dxc::CompileHlsl(std::string(src), std::wstring(target), &out, &err) == 0 &&
           !out.empty();
}

inline bool LooksLikeDxcUnavailable(const std::string& err) {
    return err.find("dxcompiler") != std::string::npos ||
           err.find("dxc") != std::string::npos;
}

inline bool WaitFence(ID3D12Fence* fence, uint64_t value) {
    if (!fence) return false;
    const ULONGLONG deadline = GetTickCount64() + 30000ull;
    for (;;) {
        if (fence->GetCompletedValue() >= value) return true;
        if (GetTickCount64() > deadline) return false;
        Sleep(2);
    }
}

inline void SubmitLists(ID3D12CommandQueue* queue, ID3D12CommandList* const* lists, UINT count) {
    if (!queue) return;
    void** qvt = *reinterpret_cast<void***>(queue);
    auto origExec = reinterpret_cast<mh::emu::PFN_QueueExecuteCommandLists>(qvt[10]);
    mh::emu::HandleExecuteCommandLists(queue, count, lists, origExec);
}

inline void SetEnvA(const char* name, const char* value) {
    if (!name) return;
    if (value) {
        _putenv_s(name, value);
        SetEnvironmentVariableA(name, value);
    } else {
        _putenv_s(name, "");
        SetEnvironmentVariableA(name, nullptr);
    }
}

inline void ClearEnvVars() {
    static const wchar_t* kVars[] = {
        L"MESH_HYBRID_CACHE_DIR",       L"MESH_HYBRID_LOG_DIR",
        L"MESH_HYBRID_CAPTURE",         L"MESH_HYBRID_BARRIER_FUSION",
        L"MESH_HYBRID_TOPO_CACHE",      L"MESH_HYBRID_TOPO_CACHE_MB",
        L"MESH_HYBRID_AUTO_FAST",       L"MESH_HYBRID_NO_PSO_CACHE",
        L"MESH_HYBRID_PACKED_ATTR",     L"MESH_HYBRID_FAST_R16_MODE",
        L"MESH_HYBRID_SCRATCH_MB",      L"MESH_HYBRID_MAX_INFLIGHT",
        L"MESH_HYBRID_TRACE_ROOTS",     L"MESH_HYBRID_TRACE_SLOTS",
        L"MESH_HYBRID_REGISTRY",        L"MESH_HYBRID_D3D12_DEBUG",
        L"MESH_HYBRID_TIER0",
    };
    for (const wchar_t* v : kVars) SetEnvironmentVariableW(v, nullptr);
    _putenv_s("MESH_HYBRID_FAST_R16_MODE", "");
    mh::emu::ResetTraceRootsStateForTest();
}

struct GpuEnv {
    HMODULE mod = nullptr;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12Device2> dev2;
    ComPtr<ID3D12InfoQueue> iq;
    ComPtr<ID3D12CommandQueue> queue;
    std::filesystem::path tempRoot;
    std::wstring logDir;
    std::wstring cacheDir;
    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serializeVrs = nullptr;
    PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createDeser = nullptr;
    bool debugLayer = false;
    bool ok = false;
};

struct GpuEnvOptions {
    bool enableDebug = true;
    bool capture = false;
    bool packedAttrOff = true;
};

inline void ResetTestOverrides() noexcept {
    mh::emu::SetBarrierFusionOverrideForTest(-1);
    mh::emu::SetTopoCacheEnabledOverrideForTest(-1);
    mh::emu::SetAutoFastOverrideForTest(-1);
    mh::emu::SetScratchPoolMbOverrideForTest(-1);
    mh::emu::DebugResetScratchStats();
    mh::emu::DebugResetInflightStats();
}

inline void TeardownEnv(GpuEnv& env) {
    ClearEnvVars();
    if (env.dev) mh::emu::OnDeviceDestroyed(env.dev.Get());
    env.queue.Reset();
    env.iq.Reset();
    env.dev2.Reset();
    env.dev.Reset();
    // No se descarga d3d12.dll: los objetos COM/estado emulado pueden seguir
    // vivos hasta el final del proceso y sus vtables residen en el modulo.
    if (env.mod) env.mod = nullptr;
    if (!env.tempRoot.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(env.tempRoot, ec);
    }
    env.ok = false;
}

inline bool SetupEnv(const char* testName, const wchar_t* tag, const GpuEnvOptions& opt,
                     GpuEnv& env) {
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 12 >= MAX_PATH) {
        std::printf("%s: SKIP (SystemDirectory)\n", testName);
        return false;
    }
    std::wstring d3dPath(sys);
    d3dPath += L"\\d3d12.dll";
    env.mod = LoadLibraryExW(d3dPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!env.mod) env.mod = LoadLibraryW(d3dPath.c_str());
    if (!env.mod) {
        std::printf("%s: SKIP (System32\\d3d12.dll no cargable)\n", testName);
        return false;
    }
    using FnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using FnGetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    auto createDevice = reinterpret_cast<FnCreateDevice>(
        reinterpret_cast<void*>(GetProcAddress(env.mod, "D3D12CreateDevice")));
    auto getDebugInterface = reinterpret_cast<FnGetDebugInterface>(
        reinterpret_cast<void*>(GetProcAddress(env.mod, "D3D12GetDebugInterface")));
    env.serializeVrs = reinterpret_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        reinterpret_cast<void*>(GetProcAddress(env.mod, "D3D12SerializeVersionedRootSignature")));
    env.createDeser = reinterpret_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER>(
        reinterpret_cast<void*>(GetProcAddress(env.mod,
                                               "D3D12CreateVersionedRootSignatureDeserializer")));
    if (!createDevice || !getDebugInterface || !env.serializeVrs || !env.createDeser) {
        TeardownEnv(env);
        std::printf("%s: SKIP (exports D3D12 incompletos)\n", testName);
        return false;
    }
    if (opt.enableDebug) {
        ID3D12Debug* debug = nullptr;
        const HRESULT dhr =
            getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(&debug));
        if (FAILED(dhr) || !debug) {
            TeardownEnv(env);
            std::printf("%s: SKIP (Debug Layer no disponible hr=0x%08x)\n", testName,
                        static_cast<unsigned>(dhr));
            return false;
        }
        debug->EnableDebugLayer();
        debug->Release();
        env.debugLayer = true;
    }

    wchar_t tempBase[MAX_PATH] = {};
    const DWORD tn = GetTempPathW(MAX_PATH, tempBase);
    if (!tn || tn + 64 >= MAX_PATH) {
        TeardownEnv(env);
        std::printf("%s: SKIP (GetTempPathW)\n", testName);
        return false;
    }
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    env.tempRoot = std::filesystem::path(tempBase) /
                   (std::wstring(L"mh_v0101x_") + tag + L"_" +
                    std::to_wstring(GetCurrentProcessId()) + L"_" +
                    std::to_wstring(static_cast<unsigned long long>(stamp)));
    std::filesystem::remove_all(env.tempRoot, ec);
    const std::filesystem::path logDirPath = env.tempRoot / L"logs";
    const std::filesystem::path cacheRootPath = env.tempRoot / L"cache" / L"translated";
    std::filesystem::create_directories(cacheRootPath, ec);
    std::filesystem::create_directories(logDirPath, ec);
    if (ec) {
        TeardownEnv(env);
        std::printf("%s: SKIP (temp dir)\n", testName);
        return false;
    }
    env.logDir = logDirPath.wstring();
    env.cacheDir = cacheRootPath.wstring();

    ClearEnvVars();
    SetEnvironmentVariableW(L"MESH_HYBRID_CACHE_DIR", env.cacheDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_LOG_DIR", env.logDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_CAPTURE", opt.capture ? L"1" : L"0");
    SetEnvironmentVariableW(L"MESH_HYBRID_BARRIER_FUSION", L"0");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE", L"off");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE_MB", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_AUTO_FAST", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"0");
    if (opt.packedAttrOff) SetEnvironmentVariableW(L"MESH_HYBRID_PACKED_ATTR", L"off");
    mh::emu::SetRootSigApi(env.serializeVrs, env.createDeser);
    (void)mh::LogInit(env.logDir, false, false, std::wstring(), opt.capture);
    mh::emu::Init(env.logDir, env.logDir, env.logDir);

    ID3D12Device* rawDev = nullptr;
    HRESULT hr = E_FAIL;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1,
                                        D3D_FEATURE_LEVEL_12_0};
    for (D3D_FEATURE_LEVEL fl : levels) {
        hr = createDevice(nullptr, fl, __uuidof(ID3D12Device), reinterpret_cast<void**>(&rawDev));
        if (SUCCEEDED(hr) && rawDev) break;
    }
    if (FAILED(hr) || !rawDev) {
        TeardownEnv(env);
        std::printf("%s: SKIP (sin dispositivo D3D12 hr=0x%08x)\n", testName,
                    static_cast<unsigned>(hr));
        return false;
    }
    env.dev.Attach(rawDev);
    if (opt.enableDebug) {
        if (FAILED(env.dev->QueryInterface(__uuidof(ID3D12InfoQueue),
                                           reinterpret_cast<void**>(env.iq.GetAddressOf()))) ||
            !env.iq) {
            TeardownEnv(env);
            std::printf("%s: SKIP (ID3D12InfoQueue no disponible)\n", testName);
            return false;
        }
    }
    if (FAILED(env.dev->QueryInterface(__uuidof(ID3D12Device2),
                                       reinterpret_cast<void**>(env.dev2.GetAddressOf()))) ||
        !env.dev2) {
        TeardownEnv(env);
        std::printf("%s: SKIP (sin ID3D12Device2)\n", testName);
        return false;
    }
    mh::emu::SetDeviceNative16(env.dev.Get(), true);
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    qd.NodeMask = 0;
    hr = env.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(env.queue.GetAddressOf()));
    if (FAILED(hr) || !env.queue) {
        TeardownEnv(env);
        std::printf("%s: SKIP (CreateCommandQueue fallo)\n", testName);
        return false;
    }
    mh::emu::OnDeviceCreated(env.dev.Get());
    env.ok = true;
    return true;
}
struct IqStats {
    unsigned errors = 0;
    unsigned warnings = 0;
    bool hasId660 = false;
};

inline IqStats ReadIq(ID3D12InfoQueue* iq, const char* label, bool print) {
    IqStats st{};
    if (!iq) return st;
    const UINT64 total = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < total; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0) continue;
        std::vector<uint8_t> buf(static_cast<size_t>(len));
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len)) || !msg) continue;
        const int sev = static_cast<int>(msg->Severity);
        if (static_cast<unsigned>(msg->ID) == 660u) st.hasId660 = true;
        if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) {
            ++st.errors;
        } else if (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
            ++st.warnings;
        }
        if (print && sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
            std::string desc;
            if (msg->pDescription && msg->DescriptionByteLength > 0) {
                desc.assign(msg->pDescription, static_cast<size_t>(msg->DescriptionByteLength));
            }
            std::fprintf(stderr, "[v0101x-gpu] %s severity=%d id=%d desc=%s\n", label, sev,
                         static_cast<int>(msg->ID), desc.c_str());
        }
    }
    return st;
}

inline void CheckIqClean(ID3D12InfoQueue* iq, const char* label) {
    if (!iq) return;
    const IqStats st = ReadIq(iq, label, true);
    CheckS(st.errors == 0, std::string("GPU (") + label + "): InfoQueue 0 errores");
    CheckS(st.warnings == 0, std::string("GPU (") + label + "): InfoQueue 0 warnings");
    iq->ClearStoredMessages();
}

// Igual que CheckIqClean pero ademas exige ausencia de mensajes con ID 660.
inline void CheckIqCleanNo660(ID3D12InfoQueue* iq, const char* label) {
    if (!iq) return;
    const IqStats st = ReadIq(iq, label, true);
    CheckS(st.errors == 0, std::string("GPU (") + label + "): InfoQueue 0 errores");
    CheckS(st.warnings == 0, std::string("GPU (") + label + "): InfoQueue 0 warnings");
    CheckS(!st.hasId660, std::string("GPU (") + label + "): sin ID 660 linkage");
    iq->ClearStoredMessages();
}

inline ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* dev, UINT64 size, D3D12_HEAP_TYPE heap,
                                           D3D12_RESOURCE_STATES state, const char* label) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> res;
    const HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                    IID_PPV_ARGS(res.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && res != nullptr, std::string("CreateCommittedResource ") + label);
    return res;
}

inline ComPtr<ID3D12Resource> CreateUploadU32s(ID3D12Device* dev,
                                               const std::vector<uint32_t>& values,
                                               const char* label) {
    const size_t count = (std::max)(values.size(), static_cast<size_t>(16));
    ComPtr<ID3D12Resource> res =
        CreateBuffer(dev, static_cast<UINT64>(count) * 4u, D3D12_HEAP_TYPE_UPLOAD,
                     D3D12_RESOURCE_STATE_GENERIC_READ, label);
    if (!res) return res;
    void* mapped = nullptr;
    const D3D12_RANGE rr{0, 0};
    const HRESULT hr = res->Map(0, &rr, &mapped);
    CheckS(SUCCEEDED(hr) && mapped != nullptr, std::string(label) + ": Map upload");
    if (FAILED(hr) || !mapped) return nullptr;
    std::memset(mapped, 0, count * 4u);
    auto* p = static_cast<uint32_t*>(mapped);
    for (size_t i = 0; i < values.size(); ++i) p[i] = values[i];
    res->Unmap(0, nullptr);
    return res;
}

inline ComPtr<ID3D12Resource> CreateTexRt(ID3D12Device* dev, const char* label) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = kRtSize;
    rd.Height = kRtSize;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D12Resource> res;
    const HRESULT hr = dev->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
        IID_PPV_ARGS(res.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && res != nullptr, std::string("CreateTexRt ") + label);
    return res;
}

inline ComPtr<ID3D12Resource> CreateDepthTex(ID3D12Device* dev, const char* label) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = kRtSize;
    rd.Height = kRtSize;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_D32_FLOAT;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = DXGI_FORMAT_D32_FLOAT;
    cv.DepthStencil.Depth = 1.0f;
    cv.DepthStencil.Stencil = 0;
    ComPtr<ID3D12Resource> res;
    const HRESULT hr = dev->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
        IID_PPV_ARGS(res.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && res != nullptr, std::string("CreateDepthTex ") + label);
    return res;
}

inline ComPtr<ID3D12DescriptorHeap> CreateRtvHeap(ID3D12Device* dev, ID3D12Resource* rt,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE& outCpu,
                                                  const char* label) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> heap;
    const HRESULT hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && heap != nullptr, std::string("CreateRtvHeap ") + label);
    if (!heap) return nullptr;
    outCpu = heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(rt, nullptr, outCpu);
    return heap;
}

inline ComPtr<ID3D12DescriptorHeap> CreateDsvHeap(ID3D12Device* dev, ID3D12Resource* depth,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE& outCpu,
                                                  const char* label) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> heap;
    const HRESULT hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && heap != nullptr, std::string("CreateDsvHeap ") + label);
    if (!heap) return nullptr;
    outCpu = heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dsv.Flags = D3D12_DSV_FLAG_NONE;
    dev->CreateDepthStencilView(depth, &dsv, outCpu);
    return heap;
}

inline std::vector<uint8_t> SerializeRs(PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize,
                                        const D3D12_ROOT_PARAMETER1* params, UINT nParams,
                                        D3D12_ROOT_SIGNATURE_FLAGS flags) {
    std::vector<uint8_t> out;
    if (!serialize) return out;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1.NumParameters = nParams;
    vd.Desc_1_1.pParameters = params;
    vd.Desc_1_1.NumStaticSamplers = 0;
    vd.Desc_1_1.pStaticSamplers = nullptr;
    vd.Desc_1_1.Flags = flags;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = serialize(&vd, &blob, &err);
    if (SUCCEEDED(hr) && blob) {
        const auto* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
        out.assign(p, p + blob->GetBufferSize());
    } else if (err && err->GetBufferPointer()) {
        std::fprintf(stderr, "[v0101x-gpu] SerializeRs err: %s\n",
                     static_cast<const char*>(err->GetBufferPointer()));
    }
    if (blob) blob->Release();
    if (err) err->Release();
    return out;
}

inline bool CreateHostRootSig(GpuEnv& env, const D3D12_ROOT_PARAMETER1* params, UINT nParams,
                              D3D12_ROOT_SIGNATURE_FLAGS flags,
                              ComPtr<ID3D12RootSignature>& outHostRs, const char* label) {
    const std::vector<uint8_t> raw = SerializeRs(env.serializeVrs, params, nParams, flags);
    if (raw.empty()) {
        CheckS(false, std::string(label) + ": serializar root signature");
        return false;
    }
    std::vector<uint8_t> canonical;
    if (!mh::emu::CanonicalizeRootSignature(raw.data(), raw.size(), canonical)) canonical = raw;
    mh::emu::RootSigRewrite rw;
    if (!mh::emu::BuildRootSignatureVariants(canonical.data(), canonical.size(), rw, false) ||
        !rw.rewriteGfx || rw.gfxBlob.empty() || rw.computeBlob.empty()) {
        CheckS(false, std::string(label) + ": BuildRootSignatureVariants");
        return false;
    }
    std::vector<uint8_t> hostBlob;
    if (!mh::emu::BuildHostRootSignatureBlob(canonical.data(), canonical.size(), hostBlob)) {
        hostBlob = canonical;
    }
    HRESULT hr = env.dev->CreateRootSignature(0, hostBlob.data(), hostBlob.size(),
                                              IID_PPV_ARGS(outHostRs.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && outHostRs != nullptr, std::string(label) + ": CreateRootSignature host");
    if (!outHostRs) return false;
    ComPtr<ID3D12RootSignature> gfxAux;
    hr = env.dev->CreateRootSignature(0, rw.gfxBlob.data(), rw.gfxBlob.size(),
                                      IID_PPV_ARGS(gfxAux.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && gfxAux != nullptr, std::string(label) + ": CreateRootSignature gfx aux");
    ComPtr<ID3D12RootSignature> compAux;
    hr = env.dev->CreateRootSignature(0, rw.computeBlob.data(), rw.computeBlob.size(),
                                      IID_PPV_ARGS(compAux.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && compAux != nullptr,
           std::string(label) + ": CreateRootSignature compute aux");
    if (!gfxAux || !compAux) return false;
    mh::emu::RegisterRootSignatureExt(outHostRs.Get(), 0, canonical.data(), canonical.size(), rw,
                                      gfxAux.Detach(), compAux.Detach());
    return true;
}
inline bool CreateSimpleRootSig(GpuEnv& env, ComPtr<ID3D12RootSignature>& out) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants.ShaderRegister = 0;
    p.Constants.RegisterSpace = 0;
    p.Constants.Num32BitValues = 4;
    p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return CreateHostRootSig(env, &p, 1, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT,
                             out, "simple_rs");
}

inline bool CreateTableRootSig(GpuEnv& env, ComPtr<ID3D12RootSignature>& out) {
    D3D12_DESCRIPTOR_RANGE1 range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    range.RegisterSpace = 0;
    range.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
    range.OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p.DescriptorTable.NumDescriptorRanges = 1;
    p.DescriptorTable.pDescriptorRanges = &range;
    p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return CreateHostRootSig(env, &p, 1, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT,
                             out, "table_rs");
}

inline void* CreateMeshPsoCustom(GpuEnv& env, ID3D12RootSignature* rs,
                                 const std::vector<uint8_t>& ms,
                                 const std::vector<uint8_t>* ps,
                                 const D3D12_RASTERIZER_DESC& rasterizer,
                                 const D3D12_DEPTH_STENCIL_DESC& depth, bool includeDepthFormat,
                                 DXGI_FORMAT depthFormat, const char* label) {
    std::vector<char> stream;
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, rasterizer);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, depth);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, DefaultRtFormats());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
    if (includeDepthFormat) {
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, depthFormat);
    }
    D3D12_SHADER_BYTECODE msBc{ms.data(), ms.size()};
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, msBc);
    if (ps && !ps->empty()) {
        D3D12_SHADER_BYTECODE psBc{ps->data(), ps->size()};
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
    }
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
    D3D12_PIPELINE_STATE_STREAM_DESC sd{};
    sd.SizeInBytes = stream.size();
    sd.pPipelineStateSubobjectStream = stream.data();
    mh::StreamView sv(&sd);
    CheckS(sv.ok, std::string(label) + ": StreamView mesh parsea");
    if (!sv.ok) return nullptr;
    const mh::emu::EmuDeviceOps devOps = DeviceOps();
    void* outPso = nullptr;
    const HRESULT hr = mh::emu::HandleCreateMeshPipelineState(
        env.dev2.Get(), sv, &sd, __uuidof(ID3D12PipelineState), &outPso, devOps);
    CheckS(SUCCEEDED(hr) && outPso != nullptr,
           std::string(label) + ": HandleCreateMeshPipelineState");
    return outPso;
}

inline void* CreateMeshPso(GpuEnv& env, ID3D12RootSignature* rs, const std::vector<uint8_t>& ms,
                           const std::vector<uint8_t>& ps, const char* label) {
    return CreateMeshPsoCustom(env, rs, ms, &ps, DefaultRasterizer(), DefaultDepthDisabled(), false,
                              DXGI_FORMAT_UNKNOWN, label);
}

struct TableBinding {
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};
    UINT gpuInc = 0;
    ComPtr<ID3D12Resource> upload;
};

inline TableBinding CreateTableBinding(GpuEnv& env, UINT descCount, const char* label) {
    TableBinding tb{};
    tb.upload = CreateBuffer(env.dev.Get(), 256, D3D12_HEAP_TYPE_UPLOAD,
                             D3D12_RESOURCE_STATE_GENERIC_READ, label);
    if (!tb.upload) return tb;
    {
        void* mapped = nullptr;
        const D3D12_RANGE rr{0, 0};
        const HRESULT mhr = tb.upload->Map(0, &rr, &mapped);
        CheckS(SUCCEEDED(mhr) && mapped != nullptr, std::string(label) + ": Map upload CBV");
        if (FAILED(mhr) || !mapped) return tb;
        std::memset(mapped, 0, 256);
        auto* p = static_cast<uint32_t*>(mapped);
        p[0] = 1u;
        p[1] = 0u;
        p[2] = 100u;
        p[3] = 21u;
        tb.upload->Unmap(0, nullptr);
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = descCount;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    const HRESULT hr = env.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(tb.heap.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && tb.heap != nullptr, std::string(label) + ": CreateDescriptorHeap CBV");
    if (!tb.heap) return tb;
    const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = tb.heap->GetCPUDescriptorHandleForHeapStart();
    tb.gpuStart = tb.heap->GetGPUDescriptorHandleForHeapStart();
    tb.gpuInc = env.dev->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT64 va = tb.upload->GetGPUVirtualAddress();
    for (UINT i = 0; i < descCount; ++i) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
        cbv.BufferLocation = va;
        cbv.SizeInBytes = 256;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
        cpu.ptr = cpuStart.ptr + static_cast<SIZE_T>(i) * static_cast<SIZE_T>(tb.gpuInc);
        env.dev->CreateConstantBufferView(&cbv, cpu);
    }
    return tb;
}

inline D3D12_GPU_DESCRIPTOR_HANDLE TableHandle(const TableBinding& tb, UINT idx) {
    D3D12_GPU_DESCRIPTOR_HANDLE h{};
    h.ptr = tb.gpuStart.ptr + static_cast<UINT64>(tb.gpuInc) * static_cast<UINT64>(idx);
    return h;
}

inline ID3D12CommandSignature* CreateMeshSignature(GpuEnv& env, ID3D12RootSignature* rootSig,
                                                   UINT stride, const char* label) {
    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    D3D12_COMMAND_SIGNATURE_DESC desc{};
    desc.ByteStride = stride;
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &arg;
    desc.NodeMask = 0;
    ID3D12CommandSignature* sig = nullptr;
    const HRESULT hr = env.dev->CreateCommandSignature(&desc, rootSig, IID_PPV_ARGS(&sig));
    CheckS(SUCCEEDED(hr) && sig != nullptr, std::string(label) + ": CreateCommandSignature mesh");
    if (sig) mh::emu::RegisterCommandSignature(sig, &desc, rootSig, true);
    return sig;
}

inline ID3D12CommandSignature* CreatePrefixMeshSignature(GpuEnv& env, ID3D12RootSignature* rootSig,
                                                         const char* label) {
    D3D12_INDIRECT_ARGUMENT_DESC args[2]{};
    args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    args[0].Constant.RootParameterIndex = 0;
    args[0].Constant.DestOffsetIn32BitValues = 0;
    args[0].Constant.Num32BitValuesToSet = 4;
    args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    D3D12_COMMAND_SIGNATURE_DESC desc{};
    desc.ByteStride = 32;
    desc.NumArgumentDescs = 2;
    desc.pArgumentDescs = args;
    desc.NodeMask = 0;
    ID3D12CommandSignature* sig = nullptr;
    const HRESULT hr = env.dev->CreateCommandSignature(&desc, rootSig, IID_PPV_ARGS(&sig));
    CheckS(SUCCEEDED(hr) && sig != nullptr, std::string(label) + ": CreateCommandSignature prefix");
    if (sig) mh::emu::RegisterCommandSignature(sig, &desc, rootSig, true);
    return sig;
}

inline bool CreateAllocAndCl(GpuEnv& env, ComPtr<ID3D12CommandAllocator>& alloc,
                             ComPtr<ID3D12GraphicsCommandList6>& cl, const char* label) {
    HRESULT hr = env.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(alloc.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && alloc != nullptr, std::string(label) + ": CreateCommandAllocator");
    if (!alloc) return false;
    hr = env.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                    __uuidof(ID3D12GraphicsCommandList6),
                                    reinterpret_cast<void**>(cl.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && cl != nullptr, std::string(label) + ": CreateCommandList6");
    return cl != nullptr;
}

inline bool CreateCmdObjects(GpuEnv& env, ComPtr<ID3D12CommandAllocator>& alloc,
                             ComPtr<ID3D12GraphicsCommandList6>& cl, ComPtr<ID3D12Fence>& fence,
                             const char* label) {
    if (!CreateAllocAndCl(env, alloc, cl, label)) return false;
    const HRESULT hr =
        env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && fence != nullptr, std::string(label) + ": CreateFence");
    return fence != nullptr;
}

inline void SetupGraphics(GpuEnv& env, ID3D12GraphicsCommandList* cl,
                          ID3D12RootSignature* hostRs, void* pso, ID3D12DescriptorHeap* heap,
                          const char* label) {
    (void)env;
    mh::track::OnCmdReset(cl, nullptr);
    if (heap) {
        ID3D12DescriptorHeap* heaps[1] = {heap};
        cl->SetDescriptorHeaps(1, heaps);
    }
    CheckS(hostRs != nullptr, std::string(label) + ": hostRs");
    if (hostRs) {
        mh::track::OnCmdSetRootSignature(cl, true, hostRs);
        cl->SetGraphicsRootSignature(hostRs);
    }
    CheckS(pso != nullptr, std::string(label) + ": meshPso");
    if (pso) {
        mh::track::OnCmdSetPso(cl, pso);
        cl->SetPipelineState(static_cast<ID3D12PipelineState*>(pso));
    }
}

inline void SetRenderTargets(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                             const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    cl->OMSetRenderTargets(1, &rtv, FALSE, dsv);
}

inline void ClearRtAndViewport(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                               const D3D12_CPU_DESCRIPTOR_HANDLE* dsv, bool clearDepth,
                               FLOAT depthValue) {
    SetRenderTargets(cl, rtv, dsv);
    const FLOAT clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    cl->ClearRenderTargetView(rtv, clear, 0, nullptr);
    if (dsv && clearDepth) {
        cl->ClearDepthStencilView(*dsv, D3D12_CLEAR_FLAG_DEPTH, depthValue, 0, 0, nullptr);
    }
    D3D12_VIEWPORT vp{};
    vp.Width = static_cast<float>(kRtSize);
    vp.Height = static_cast<float>(kRtSize);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    cl->RSSetViewports(1, &vp);
    D3D12_RECT rect{0, 0, static_cast<LONG>(kRtSize), static_cast<LONG>(kRtSize)};
    cl->RSSetScissorRects(1, &rect);
}

inline void SetGfxConsts(ID3D12GraphicsCommandList* cl, const UINT vals[4]) {
    cl->SetGraphicsRoot32BitConstants(0, 4, vals, 0);
    mh::track::OnCmdRootConstN(cl, true, 0, 4, vals, 0);
}

inline void SetPsoTracked(ID3D12GraphicsCommandList* cl, void* pso) {
    cl->SetPipelineState(static_cast<ID3D12PipelineState*>(pso));
    mh::track::OnCmdSetPso(cl, pso);
}

inline void SetTableHandle(ID3D12GraphicsCommandList* cl, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    cl->SetGraphicsRootDescriptorTable(0, h);
    mh::track::OnCmdRootTable(cl, true, 0, h.ptr);
}

inline void TransitionRes(ID3D12GraphicsCommandList* cl, ID3D12Resource* res,
                          D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    bar.Transition.pResource = res;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bar.Transition.StateBefore = before;
    bar.Transition.StateAfter = after;
    cl->ResourceBarrier(1, &bar);
}

inline void CopyRtToReadbackAt(ID3D12GraphicsCommandList* cl, ID3D12Resource* rt,
                               ID3D12Resource* rb, uint64_t rbOffset) {
    TransitionRes(cl, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = rbOffset;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = kRtSize;
    dst.PlacedFootprint.Footprint.Height = kRtSize;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = kReadbackRowPitch;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    TransitionRes(cl, rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

inline void SignalAndWait(GpuEnv& env, ID3D12Fence* fence, uint64_t value, const char* label) {
    CheckS(SUCCEEDED(env.queue->Signal(fence, value)), std::string(label) + ": Signal");
    CheckS(WaitFence(fence, value), std::string(label) + ": fence completa");
}

inline bool SubmitAndWait(GpuEnv& env, ID3D12GraphicsCommandList* cl, ID3D12Fence* fence,
                          uint64_t value, const char* label) {
    const HRESULT chr = cl->Close();
    CheckS(SUCCEEDED(chr), std::string(label) + ": Close");
    ID3D12CommandList* lists[1] = {static_cast<ID3D12CommandList*>(cl)};
    SubmitLists(env.queue.Get(), lists, 1);
    SignalAndWait(env, fence, value, label);
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    CheckS(SUCCEEDED(rr), std::string(label) + ": device no removido");
    return SUCCEEDED(chr) && SUCCEEDED(rr);
}

inline bool MapReadback(ID3D12Resource* rb, uint64_t bytes, const uint8_t** out,
                        const char* label) {
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    const HRESULT hr = rb->Map(0, &range, &mapped);
    CheckS(SUCCEEDED(hr) && mapped != nullptr, std::string(label) + ": Map readback");
    if (FAILED(hr) || !mapped) return false;
    *out = static_cast<const uint8_t*>(mapped);
    return true;
}

inline void UnmapReadback(ID3D12Resource* rb) { rb->Unmap(0, nullptr); }

inline void CheckPixelAt(const uint8_t* base, uint64_t slot, uint32_t x, uint32_t y,
                         uint32_t er, uint32_t eg, uint32_t eb, int tol, const char* label) {
    const uint64_t off = slot * kReadbackBytes + static_cast<uint64_t>(y) * kReadbackRowPitch +
                         static_cast<uint64_t>(x) * 4u;
    const int r = base[off + 0];
    const int g = base[off + 1];
    const int b = base[off + 2];
    const bool ok = std::abs(r - static_cast<int>(er)) <= tol &&
                    std::abs(g - static_cast<int>(eg)) <= tol &&
                    std::abs(b - static_cast<int>(eb)) <= tol;
    if (!ok) {
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "%s: slot %llu pixel(%u,%u)=(%d,%d,%d) esperado=(%u,%u,%u) tol=%d", label,
                      static_cast<unsigned long long>(slot), x, y, r, g, b, er, eg, eb, tol);
        Check(false, buf);
    }
}

inline void CheckAllPixels(const uint8_t* base, uint64_t slot, uint32_t er, uint32_t eg,
                           uint32_t eb, int tol, const char* label) {
    for (uint32_t y = 0; y < kRtSize; ++y) {
        for (uint32_t x = 0; x < kRtSize; ++x) {
            CheckPixelAt(base, slot, x, y, er, eg, eb, tol, label);
        }
    }
}

inline void CollectSlotPixels(const uint8_t* base, uint64_t slot, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(kRtSize * kRtSize * 4u);
    for (uint32_t y = 0; y < kRtSize; ++y) {
        for (uint32_t x = 0; x < kRtSize; ++x) {
            const uint64_t off = slot * kReadbackBytes +
                                 static_cast<uint64_t>(y) * kReadbackRowPitch +
                                 static_cast<uint64_t>(x) * 4u;
            out.insert(out.end(), base + off, base + off + 4);
        }
    }
}

inline void CheckSlotsEqual(const uint8_t* base, uint64_t slotA, uint64_t slotB,
                            const char* label) {
    for (uint32_t y = 0; y < kRtSize; ++y) {
        for (uint32_t x = 0; x < kRtSize; ++x) {
            const uint64_t offA = slotA * kReadbackBytes +
                                  static_cast<uint64_t>(y) * kReadbackRowPitch +
                                  static_cast<uint64_t>(x) * 4u;
            const uint64_t offB = slotB * kReadbackBytes +
                                  static_cast<uint64_t>(y) * kReadbackRowPitch +
                                  static_cast<uint64_t>(x) * 4u;
            if (std::memcmp(base + offA, base + offB, 4) != 0) {
                char buf[256];
                std::snprintf(buf, sizeof buf,
                              "%s: pixel(%u,%u) difiere slot%llu=(%u,%u,%u,%u) slot%llu=(%u,%u,%u,%u)",
                              label, x, y, static_cast<unsigned long long>(slotA), base[offA + 0],
                              base[offA + 1], base[offA + 2], base[offA + 3],
                              static_cast<unsigned long long>(slotB), base[offB + 0],
                              base[offB + 1], base[offB + 2], base[offB + 3]);
                Check(false, buf);
                return;
            }
        }
    }
}

inline void DestroyClState(void* cl) {
    mh::emu::OnClReset(cl);
    mh::track::OnCmdDestroyed(cl);
}

class SpinBarrier {
public:
    explicit SpinBarrier(int parties) : parties_(parties) {}
    void wait() {
        const int gen = generation_.load(std::memory_order_acquire);
        if (arrived_.fetch_add(1, std::memory_order_acq_rel) + 1 == parties_) {
            arrived_.store(0, std::memory_order_release);
            generation_.fetch_add(1, std::memory_order_acq_rel);
        } else {
            while (generation_.load(std::memory_order_acquire) == gen) {
                YieldProcessor();
            }
        }
    }

private:
    int parties_;
    std::atomic<int> arrived_{0};
    std::atomic<int> generation_{0};
};

inline const char* kPsCommonColorFromNrm = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; };
float4 main(PSIn i) : SV_Target {
    return float4(i.nrm.r, i.nrm.g, 77.0 / 255.0, 1.0);
}
)HLSL";

}  // namespace mh::v01015gpu
