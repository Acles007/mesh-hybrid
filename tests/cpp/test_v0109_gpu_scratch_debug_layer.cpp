// Tests GPU reales con Debug Layer para Hotfix v0.10.9 (Bloque 2):
//  (a) gpu_v0109_scratch_reuse_debug_layer: 44 DispatchMesh en un CL con
//      conteos variables (p=0, p<max_prims, p=max_prims), fusion off/on,
//      reuso de scratch >32, paridad exacta sin residuos, InfoQueue 0/0 y
//      TopologyCache HIT deja (graphics_dirty, compute_dirty)=(true,false).
//  (b) gpu_v0109_parallel_cl_scratch_debug_layer: 2 CLs grabados en 2 hilos
//      en paralelo, submitidos en orden normal e inverso, IQ 0/0, 0 solape de
//      rangos scratch/upload y pixeles correctos.
//  (c) gpu_v0109_as_and_non_as_same_cl_debug_layer: mismo CL intercala 40
//      DispatchMesh AS+MS, FAST no-AS y LINE/FALLBACK no-AS: emulated=40
//      skipped=0, IQ 0/0 y paridad por draw.
#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../src/dxil/dxc_com.h"
#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/log.h"
#include "../../src/proxy/ms_meta.h"
#include "../../src/proxy/stream.h"
#include "../../src/proxy/track.h"

using Microsoft::WRL::ComPtr;

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0109_gpu_scratch: %s\n", what);
        ++g_failures;
    }
}

void CheckS(bool cond, const std::string& what) { Check(cond, what.c_str()); }

constexpr UINT kRtSize = 8;
constexpr UINT kRowPitch = 256;
constexpr UINT64 kRtReadbackBytes = static_cast<UINT64>(kRowPitch) * kRtSize;  // 2048

// ---------------------------------------------------------------------------
// Shaders sinteticos
// ---------------------------------------------------------------------------
const char* kMsDynCounts = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[128])
{
    uint prims = p0.x;
    uint verts_n = p0.y;
    SetMeshOutputCounts(verts_n, prims);
    if (gtid < 64 && gtid < verts_n) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3((p0.z & 255u) / 255.0, (p0.w & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 128 && gtid < prims) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kPsScratch = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; };
float4 main(PSIn i) : SV_Target {
    return float4(i.nrm.x, i.nrm.y, 77.0 / 255.0, 1.0);
}
)HLSL";

const char* kMsParallel = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[128])
{
    SetMeshOutputCounts(64, 126);
    if (gtid < 64) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3((p0.x & 255u) / 255.0, (p0.y & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 126) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kMsStaticTopo = R"HLSL(
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[128])
{
    SetMeshOutputCounts(64, 126);
    if (gtid < 64) {
        uint k = gtid & 3u;
        float2 p = float2((k << 1) & 2u, k & 2u);
        VSOut v;
        v.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
        v.nrm = float3(0.0, 0.0, 1.0);
        verts[gtid] = v;
    }
    if (gtid < 126) {
        tris[gtid] = uint3(0, 1, 2);
    }
}
)HLSL";

const char* kPsStaticTopo = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; };
float4 main(PSIn i) : SV_Target { return float4(0.1, 0.2, 0.3, 1.0); }
)HLSL";

const char* kMsCull = R"HLSL(
struct VOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
struct POut { bool cull : SV_CullPrimitive; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VOut verts[64], out indices uint3 tris[128], out primitives POut prims[128])
{
    SetMeshOutputCounts(64, 128);
    if (gtid < 64) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3(1.0, 0.5, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 128) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
        prims[gtid].cull = ((gtid & 1u) != 0u);
    }
}
)HLSL";

const char* kAsSrc = R"HLSL(
struct Payload { uint indices[32]; };
groupshared Payload s_Payload;
[numthreads(32, 1, 1)]
void main(uint gtid : SV_GroupThreadID, uint dtid : SV_DispatchThreadID)
{
    bool vis = (dtid & 1u) == 0u;
    if (vis) s_Payload.indices[WavePrefixCountBits(vis)] = dtid;
    uint count = WaveActiveCountBits(vis);
    DispatchMesh(count, 1, 1, s_Payload);
}
)HLSL";

const char* kMsAs = R"HLSL(
struct Payload { uint indices[32]; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(32, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID, in payload Payload p,
          out vertices VSOut verts[3], out indices uint3 tris[1])
{
    SetMeshOutputCounts(3, 1);
    if (gtid < 3) {
        float2 q = (gtid == 0u) ? float2(-1.0, 1.0)
                 : ((gtid == 1u) ? float2(1.0, 1.0) : float2(-1.0, -1.0));
        VSOut v;
        v.pos = float4(q, 0.0, 1.0);
        v.nrm = float3(204.0 / 255.0, 51.0 / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid == 0u) {
        tris[0] = uint3(0, 1, 2);
    }
    if (p.indices[gid % 32] == 0xFFFFFFFFu) {
        verts[0].nrm = float3(0.0, 0.0, 0.0);
    }
}
)HLSL";

const char* kMsNonAs = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[128])
{
    SetMeshOutputCounts(64, 126);
    if (gtid < 64) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3((p0.x & 255u) / 255.0, (p0.y & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 126) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kMsLine = R"HLSL(
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(32, 1, 1)]
[outputtopology("line")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[12], out indices uint2 lines[12])
{
    SetMeshOutputCounts(12, 12);
    if (gtid < 12) {
        VSOut v;
        float x = -1.0 + gtid * 0.18;
        v.pos = float4(x, -0.8 + gtid * 0.14, 0.0, 1.0);
        v.nrm = float3(0.9, 0.1, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 12) {
        lines[gtid] = uint2(gtid, (gtid + 5) % 12);
    }
}
)HLSL";

const char* kPsColor = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; };
float4 main(PSIn i) : SV_Target {
    return float4(i.nrm.x, i.nrm.y, 77.0 / 255.0, 1.0);
}
)HLSL";

// ---------------------------------------------------------------------------
// Wrappers reales COM -> EmuDeviceOps / EmuClOps
// ---------------------------------------------------------------------------
HRESULT WrapCreateComputePso(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid,
                             void** out) {
    if (!dev || !d || !out) return E_POINTER;
    return dev->CreateComputePipelineState(d, riid, out);
}
HRESULT WrapCreateGfxPso(ID3D12Device2* dev2, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID riid,
                         void** out) {
    if (!dev2 || !d || !out) return E_POINTER;
    return dev2->CreatePipelineState(d, riid, out);
}
HRESULT WrapCreateBuffer(ID3D12Device* dev, D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_FLAGS flags,
                         D3D12_RESOURCE_STATES state, ID3D12Resource** out) {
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
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(out));
}
HRESULT WrapCreateRootSignature(ID3D12Device* dev, UINT nodeMask, const void* blob, SIZE_T len, REFIID riid,
                                void** out) {
    if (!dev || !blob || !out) return E_POINTER;
    return dev->CreateRootSignature(nodeMask, blob, len, riid, out);
}
HRESULT WrapCreateCommandSignature(ID3D12Device* dev, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                   ID3D12RootSignature* rootSig, REFIID riid, void** out) {
    if (!dev || !desc || !out) return E_POINTER;
    return dev->CreateCommandSignature(desc, rootSig, riid, out);
}
void STDMETHODCALLTYPE WrapResourceBarrier(ID3D12GraphicsCommandList* cl, UINT n,
                                           const D3D12_RESOURCE_BARRIER* b) {
    cl->ResourceBarrier(n, b);
}
void STDMETHODCALLTYPE WrapSetPipelineState(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    cl->SetPipelineState(pso);
}
void STDMETHODCALLTYPE WrapSetComputeRs(ID3D12GraphicsCommandList* cl, ID3D12RootSignature* rs) {
    cl->SetComputeRootSignature(rs);
}
void STDMETHODCALLTYPE WrapSetGraphicsRs(ID3D12GraphicsCommandList* cl, ID3D12RootSignature* rs) {
    cl->SetGraphicsRootSignature(rs);
}
void STDMETHODCALLTYPE WrapSetComputeTable(ID3D12GraphicsCommandList* cl, UINT idx,
                                           D3D12_GPU_DESCRIPTOR_HANDLE h) {
    cl->SetComputeRootDescriptorTable(idx, h);
}
void STDMETHODCALLTYPE WrapSetGraphicsTable(ID3D12GraphicsCommandList* cl, UINT idx,
                                            D3D12_GPU_DESCRIPTOR_HANDLE h) {
    cl->SetGraphicsRootDescriptorTable(idx, h);
}
void STDMETHODCALLTYPE WrapSetComputeConsts(ID3D12GraphicsCommandList* cl, UINT idx, UINT num,
                                            const void* data, UINT off) {
    cl->SetComputeRoot32BitConstants(idx, num, data, off);
}
void STDMETHODCALLTYPE WrapSetGraphicsConsts(ID3D12GraphicsCommandList* cl, UINT idx, UINT num,
                                             const void* data, UINT off) {
    cl->SetGraphicsRoot32BitConstants(idx, num, data, off);
}
void STDMETHODCALLTYPE WrapSetComputeCbv(ID3D12GraphicsCommandList* cl, UINT idx,
                                         D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootConstantBufferView(idx, va);
}
void STDMETHODCALLTYPE WrapSetGraphicsCbv(ID3D12GraphicsCommandList* cl, UINT idx,
                                          D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootConstantBufferView(idx, va);
}
void STDMETHODCALLTYPE WrapSetComputeSrv(ID3D12GraphicsCommandList* cl, UINT idx,
                                         D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootShaderResourceView(idx, va);
}
void STDMETHODCALLTYPE WrapSetGraphicsSrv(ID3D12GraphicsCommandList* cl, UINT idx,
                                          D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootShaderResourceView(idx, va);
}
void STDMETHODCALLTYPE WrapSetComputeUav(ID3D12GraphicsCommandList* cl, UINT idx,
                                         D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootUnorderedAccessView(idx, va);
}
void STDMETHODCALLTYPE WrapSetGraphicsUav(ID3D12GraphicsCommandList* cl, UINT idx,
                                          D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootUnorderedAccessView(idx, va);
}
void STDMETHODCALLTYPE WrapIaIndexBuffer(ID3D12GraphicsCommandList* cl, const D3D12_INDEX_BUFFER_VIEW* v) {
    cl->IASetIndexBuffer(v);
}
void STDMETHODCALLTYPE WrapIaTopology(ID3D12GraphicsCommandList* cl, D3D12_PRIMITIVE_TOPOLOGY topo) {
    cl->IASetPrimitiveTopology(topo);
}
void STDMETHODCALLTYPE WrapDispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z) {
    cl->Dispatch(x, y, z);
}
void STDMETHODCALLTYPE WrapDrawInstanced(ID3D12GraphicsCommandList* cl, UINT v, UINT i, UINT sv, UINT si) {
    cl->DrawInstanced(v, i, sv, si);
}
void STDMETHODCALLTYPE WrapDrawIndexedInstanced(ID3D12GraphicsCommandList* cl, UINT ic, UINT ii, UINT si,
                                                INT bv, UINT sinst) {
    cl->DrawIndexedInstanced(ic, ii, si, bv, sinst);
}
void STDMETHODCALLTYPE WrapExecuteIndirect(ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig,
                                           UINT maxCount, ID3D12Resource* args, UINT64 argsOff,
                                           ID3D12Resource* cnt, UINT64 cntOff) {
    cl->ExecuteIndirect(sig, maxCount, args, argsOff, cnt, cntOff);
}
void STDMETHODCALLTYPE WrapCopyBufferRegion(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, UINT64 dstOff,
                                            ID3D12Resource* src, UINT64 srcOff, UINT64 n) {
    cl->CopyBufferRegion(dst, dstOff, src, srcOff, n);
}

mh::emu::EmuDeviceOps DeviceOps() {
    mh::emu::EmuDeviceOps o{};
    o.createComputePso = &WrapCreateComputePso;
    o.createGfxPso = &WrapCreateGfxPso;
    o.createBuffer = &WrapCreateBuffer;
    o.createRootSignature = &WrapCreateRootSignature;
    o.createCommandSignature = &WrapCreateCommandSignature;
    return o;
}

mh::emu::EmuClOps ClOps() {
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
}

// ---------------------------------------------------------------------------
// Subobjetos de pipeline stream
// ---------------------------------------------------------------------------
template <typename T>
void AppendSub(std::vector<char>& out, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T& val) {
    const size_t total = mh::SubObjSizeOf<T>();
    const size_t base = out.size();
    out.resize(base + total, 0);
    mh::SubObj<T> s{};
    s.type = type;
    s.inner = val;
    static_assert(sizeof(s) <= mh::SubObjSizeOf<T>(), "SubObj cabe en su tamano alineado");
    std::memcpy(out.data() + base, &s, sizeof(s));
}

D3D12_RASTERIZER_DESC DefaultRasterizer() {
    D3D12_RASTERIZER_DESC r{};
    r.FillMode = D3D12_FILL_MODE_SOLID;
    r.CullMode = D3D12_CULL_MODE_NONE;
    r.FrontCounterClockwise = FALSE;
    r.DepthClipEnable = TRUE;
    return r;
}

D3D12_BLEND_DESC DefaultBlend() {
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

D3D12_DEPTH_STENCIL_DESC DefaultDepthDisabled() {
    D3D12_DEPTH_STENCIL_DESC d{};
    d.DepthEnable = FALSE;
    d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    d.StencilEnable = FALSE;
    for (auto* face : {&d.FrontFace, &d.BackFace}) {
        face->StencilFailOp = D3D12_STENCIL_OP_KEEP;
        face->StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        face->StencilPassOp = D3D12_STENCIL_OP_KEEP;
        face->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
    return d;
}

D3D12_RT_FORMAT_ARRAY DefaultRtFormats() {
    D3D12_RT_FORMAT_ARRAY rtf{};
    rtf.NumRenderTargets = 1;
    rtf.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    return rtf;
}

void PrintAndCheckInfoQueue(ID3D12InfoQueue* iq, const std::string& label) {
    if (!iq) return;
    unsigned errors = 0;
    unsigned warnings = 0;
    const UINT64 total = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < total; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0) continue;
        std::vector<uint8_t> buf(static_cast<size_t>(len));
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len)) || !msg) continue;
        const int sev = static_cast<int>(msg->Severity);
        if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
            std::string desc;
            if (msg->pDescription && msg->DescriptionByteLength > 0) {
                desc.assign(msg->pDescription, static_cast<size_t>(msg->DescriptionByteLength));
            }
            std::fprintf(stderr, "[v0109-gpu-scratch] %s severity=%d id=%d desc=%s\n", label.c_str(),
                         sev, static_cast<int>(msg->ID), desc.c_str());
        }
        if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) ++errors;
        else if (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) ++warnings;
    }
    CheckS(errors == 0, "GPU (" + label + "): InfoQueue 0 errores");
    CheckS(warnings == 0, "GPU (" + label + "): InfoQueue 0 warnings");
    iq->ClearStoredMessages();
}

bool WaitFence(ID3D12Fence* fence, uint64_t value) {
    if (!fence) return false;
    const ULONGLONG deadline = GetTickCount64() + 30000ull;
    for (;;) {
        if (fence->GetCompletedValue() >= value) return true;
        if (GetTickCount64() > deadline) return false;
        Sleep(5);
    }
}

void SubmitLists(ID3D12CommandQueue* queue, ID3D12CommandList* const* lists, UINT count) {
    void** qvt = *reinterpret_cast<void***>(queue);
    auto origExec = reinterpret_cast<mh::emu::PFN_QueueExecuteCommandLists>(qvt[10]);
    mh::emu::HandleExecuteCommandLists(queue, count, lists, origExec);
}

bool Compile(const char* src, const wchar_t* target, std::vector<uint8_t>& out, std::string& err) {
    return mh::dxil::dxc::CompileHlsl(src, target, &out, &err) == 0 && !out.empty();
}

bool LooksLikeDxcUnavailable(const std::string& err) {
    return err.find("dxcompiler.dll") != std::string::npos || err.find("dxcompiler") != std::string::npos;
}

// ---------------------------------------------------------------------------
// Entorno GPU (device Debug Layer + InfoQueue + cola)
// ---------------------------------------------------------------------------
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
    bool ok = false;
};

void ClearEnvVars() {
    static const wchar_t* kVars[] = {
        L"MESH_HYBRID_CACHE_DIR",      L"MESH_HYBRID_LOG_DIR",
        L"MESH_HYBRID_CAPTURE",        L"MESH_HYBRID_BARRIER_FUSION",
        L"MESH_HYBRID_TOPO_CACHE",     L"MESH_HYBRID_TOPO_CACHE_MB",
        L"MESH_HYBRID_AUTO_FAST",      L"MESH_HYBRID_NO_PSO_CACHE",
        L"MESH_HYBRID_TRACE_ROOTS",    L"MESH_HYBRID_REGISTRY",
        L"MESH_HYBRID_TRACE_SLOTS",    L"MESH_HYBRID_TIER0",
    };
    for (const wchar_t* v : kVars) SetEnvironmentVariableW(v, nullptr);
    mh::emu::ResetTraceRootsStateForTest();
}

void TeardownEnv(GpuEnv& env) {
    ClearEnvVars();
    if (env.dev) mh::emu::OnDeviceDestroyed(env.dev.Get());
    env.queue.Reset();
    env.iq.Reset();
    env.dev2.Reset();
    env.dev.Reset();
    if (env.mod) {
        FreeLibrary(env.mod);
        env.mod = nullptr;
    }
    if (!env.tempRoot.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(env.tempRoot, ec);
    }
    env.ok = false;
}

bool SetupEnv(const char* testName, const wchar_t* tag, GpuEnv& env) {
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
        reinterpret_cast<void*>(GetProcAddress(env.mod, "D3D12CreateVersionedRootSignatureDeserializer")));
    if (!createDevice || !getDebugInterface || !env.serializeVrs || !env.createDeser) {
        TeardownEnv(env);
        std::printf("%s: SKIP (exports D3D12 incompletos)\n", testName);
        return false;
    }
    ID3D12Debug* debug = nullptr;
    HRESULT hr = getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(&debug));
    if (FAILED(hr) || !debug) {
        TeardownEnv(env);
        std::printf("%s: SKIP (Debug Layer no disponible hr=0x%08x)\n", testName, static_cast<unsigned>(hr));
        return false;
    }
    debug->EnableDebugLayer();
    debug->Release();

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
                   (std::wstring(L"mh_v0109g_") + tag + L"_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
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
    SetEnvironmentVariableW(L"MESH_HYBRID_CACHE_DIR", env.cacheDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_LOG_DIR", env.logDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_CAPTURE", L"0");
    SetEnvironmentVariableW(L"MESH_HYBRID_BARRIER_FUSION", L"0");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE", L"off");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE_MB", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_AUTO_FAST", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"0");
    SetEnvironmentVariableW(L"MESH_HYBRID_REGISTRY", nullptr);
    mh::emu::ResetTraceRootsStateForTest();
    mh::emu::SetRootSigApi(env.serializeVrs, env.createDeser);
    (void)mh::LogInit(env.logDir, false, false, std::wstring(), false);
    mh::emu::Init(env.logDir, env.logDir, env.logDir);

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1,
                                        D3D_FEATURE_LEVEL_12_0};
    for (D3D_FEATURE_LEVEL fl : levels) {
        hr = createDevice(nullptr, fl, __uuidof(ID3D12Device), reinterpret_cast<void**>(env.dev.GetAddressOf()));
        if (SUCCEEDED(hr) && env.dev) break;
    }
    if (FAILED(hr) || !env.dev) {
        TeardownEnv(env);
        std::printf("%s: SKIP (sin dispositivo D3D12 hr=0x%08x)\n", testName, static_cast<unsigned>(hr));
        return false;
    }
    if (FAILED(env.dev->QueryInterface(__uuidof(ID3D12InfoQueue),
                                       reinterpret_cast<void**>(env.iq.GetAddressOf()))) ||
        !env.iq) {
        TeardownEnv(env);
        std::printf("%s: SKIP (ID3D12InfoQueue no disponible)\n", testName);
        return false;
    }
    if (FAILED(env.dev->QueryInterface(__uuidof(ID3D12Device2),
                                       reinterpret_cast<void**>(env.dev2.GetAddressOf()))) ||
        !env.dev2) {
        TeardownEnv(env);
        std::printf("%s: SKIP (sin ID3D12Device2)\n", testName);
        return false;
    }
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

// ---------------------------------------------------------------------------
// Helpers de recursos / root signature / PSO
// ---------------------------------------------------------------------------
ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* dev, UINT64 size, D3D12_HEAP_TYPE heap,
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

ComPtr<ID3D12Resource> CreateTexRt(ID3D12Device* dev) {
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
    const HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                    IID_PPV_ARGS(res.GetAddressOf()));
    Check(SUCCEEDED(hr) && res != nullptr, "CreateCommittedResource RT");
    return res;
}

ComPtr<ID3D12DescriptorHeap> CreateRtvHeap(ID3D12Device* dev, ID3D12Resource* rt,
                                           D3D12_CPU_DESCRIPTOR_HANDLE& outCpu) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> heap;
    const HRESULT hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()));
    Check(SUCCEEDED(hr) && heap != nullptr, "CreateDescriptorHeap RTV");
    if (!heap) return nullptr;
    outCpu = heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(rt, nullptr, outCpu);
    return heap;
}

ComPtr<ID3D12CommandAllocator> CreateAllocator(ID3D12Device* dev) {
    ComPtr<ID3D12CommandAllocator> alloc;
    const HRESULT hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   IID_PPV_ARGS(alloc.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && alloc != nullptr, "CreateCommandAllocator");
    return alloc;
}

ComPtr<ID3D12GraphicsCommandList6> CreateCl6(ID3D12Device* dev, ID3D12CommandAllocator* alloc) {
    ComPtr<ID3D12GraphicsCommandList6> cl;
    const HRESULT hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                              __uuidof(ID3D12GraphicsCommandList6),
                                              reinterpret_cast<void**>(cl.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && cl != nullptr, "CreateCommandList6");
    return cl;
}

bool CreateSimpleRootSig(GpuEnv& env, ComPtr<ID3D12RootSignature>& outHostRs) {
    D3D12_ROOT_PARAMETER1 params[1]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC1 d1{};
    d1.NumParameters = 1;
    d1.pParameters = params;
    d1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = d1;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = env.serializeVrs(&vd, &blob, &err);
    if (err) err->Release();
    CheckS(SUCCEEDED(hr) && blob != nullptr, "serialize root signature simple");
    if (FAILED(hr) || !blob) {
        if (blob) blob->Release();
        return false;
    }
    std::vector<uint8_t> raw;
    {
        const uint8_t* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
        raw.assign(p, p + blob->GetBufferSize());
    }
    blob->Release();
    std::vector<uint8_t> canonical;
    if (!mh::emu::CanonicalizeRootSignature(raw.data(), raw.size(), canonical)) canonical = raw;
    mh::emu::RootSigRewrite rw;
    if (!mh::emu::BuildRootSignatureVariants(canonical.data(), canonical.size(), rw, false) ||
        !rw.rewriteGfx || rw.gfxBlob.empty() || rw.computeBlob.empty()) {
        Check(false, "BuildRootSignatureVariants root sig simple");
        return false;
    }
    std::vector<uint8_t> hostBlob;
    if (!mh::emu::BuildHostRootSignatureBlob(canonical.data(), canonical.size(), hostBlob)) {
        hostBlob = canonical;
    }
    hr = env.dev->CreateRootSignature(0, hostBlob.data(), hostBlob.size(),
                                      IID_PPV_ARGS(outHostRs.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && outHostRs != nullptr, "CreateRootSignature host");
    ComPtr<ID3D12RootSignature> gfxAux;
    hr = env.dev->CreateRootSignature(0, rw.gfxBlob.data(), rw.gfxBlob.size(),
                                      IID_PPV_ARGS(gfxAux.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && gfxAux != nullptr, "CreateRootSignature gfx aux");
    ComPtr<ID3D12RootSignature> compAux;
    hr = env.dev->CreateRootSignature(0, rw.computeBlob.data(), rw.computeBlob.size(),
                                      IID_PPV_ARGS(compAux.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && compAux != nullptr, "CreateRootSignature compute aux");
    if (!outHostRs || !gfxAux || !compAux) return false;
    mh::emu::RegisterRootSignatureExt(outHostRs.Get(), 0, canonical.data(), canonical.size(), rw,
                                      gfxAux.Detach(), compAux.Detach());
    return true;
}

bool CreateCompactRootSig(GpuEnv& env, ComPtr<ID3D12RootSignature>& outHostRs, bool& outOffIsCbv) {
    D3D12_ROOT_PARAMETER1 params[3]{};
    const UINT dwords[3] = {20u, 20u, 14u};
    for (UINT i = 0; i < 3u; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[i].Constants.ShaderRegister = i;
        params[i].Constants.RegisterSpace = 0;
        params[i].Constants.Num32BitValues = dwords[i];
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC1 d1{};
    d1.NumParameters = 3;
    d1.pParameters = params;
    d1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = d1;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = env.serializeVrs(&vd, &blob, &err);
    if (err) err->Release();
    CheckS(SUCCEEDED(hr) && blob != nullptr, "serialize root signature compacta (54 DW)");
    if (FAILED(hr) || !blob) {
        if (blob) blob->Release();
        return false;
    }
    std::vector<uint8_t> raw;
    {
        const uint8_t* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
        raw.assign(p, p + blob->GetBufferSize());
    }
    blob->Release();
    std::vector<uint8_t> canonical;
    if (!mh::emu::CanonicalizeRootSignature(raw.data(), raw.size(), canonical)) canonical = raw;
    mh::emu::RootSigRewrite rw;
    if (!mh::emu::BuildRootSignatureVariants(canonical.data(), canonical.size(), rw, false) ||
        !rw.rewriteGfx || rw.gfxBlob.empty() || rw.computeBlob.empty()) {
        Check(false, "BuildRootSignatureVariants root sig compacta");
        return false;
    }
    outOffIsCbv = rw.offIsCbv;
    Check(rw.offIsCbv, "compact root sig: off_is_cbv=true (54 DW -> compact)");
    std::vector<uint8_t> hostBlob;
    if (!mh::emu::BuildHostRootSignatureBlob(canonical.data(), canonical.size(), hostBlob)) {
        hostBlob = canonical;
    }
    hr = env.dev->CreateRootSignature(0, hostBlob.data(), hostBlob.size(),
                                      IID_PPV_ARGS(outHostRs.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && outHostRs != nullptr, "CreateRootSignature host compacta");
    ComPtr<ID3D12RootSignature> gfxAux;
    hr = env.dev->CreateRootSignature(0, rw.gfxBlob.data(), rw.gfxBlob.size(),
                                      IID_PPV_ARGS(gfxAux.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && gfxAux != nullptr, "CreateRootSignature gfx aux compacta");
    ComPtr<ID3D12RootSignature> compAux;
    hr = env.dev->CreateRootSignature(0, rw.computeBlob.data(), rw.computeBlob.size(),
                                      IID_PPV_ARGS(compAux.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && compAux != nullptr, "CreateRootSignature compute aux compacta");
    if (!outHostRs || !gfxAux || !compAux) return false;
    mh::emu::RegisterRootSignatureExt(outHostRs.Get(), 0, canonical.data(), canonical.size(), rw,
                                      gfxAux.Detach(), compAux.Detach());
    return true;
}

void* CreateMeshPso(ID3D12Device2* dev2, ID3D12RootSignature* rs, const std::vector<uint8_t>& ms,
                    const std::vector<uint8_t>& ps, const std::vector<uint8_t>* asBytes, const char* label) {
    std::vector<char> stream;
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, DefaultRasterizer());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, DefaultDepthDisabled());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, DefaultRtFormats());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
    if (asBytes && !asBytes->empty()) {
        D3D12_SHADER_BYTECODE asBc{asBytes->data(), asBytes->size()};
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, asBc);
    }
    D3D12_SHADER_BYTECODE msBc{ms.data(), ms.size()};
    D3D12_SHADER_BYTECODE psBc{ps.data(), ps.size()};
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, msBc);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
    D3D12_PIPELINE_STATE_STREAM_DESC sd{};
    sd.SizeInBytes = stream.size();
    sd.pPipelineStateSubobjectStream = stream.data();
    mh::StreamView sv(&sd);
    CheckS(sv.ok, std::string(label) + ": StreamView mesh parsea");
    if (!sv.ok) return nullptr;
    const mh::emu::EmuDeviceOps devOps = DeviceOps();
    void* outPso = nullptr;
    const HRESULT hr = mh::emu::HandleCreateMeshPipelineState(dev2, sv, &sd, __uuidof(ID3D12PipelineState),
                                                              &outPso, devOps);
    CheckS(SUCCEEDED(hr) && outPso != nullptr, std::string(label) + ": HandleCreateMeshPipelineState");
    return outPso;
}

void TransitionResource(ID3D12GraphicsCommandList* cl, ID3D12Resource* res, D3D12_RESOURCE_STATES before,
                        D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    bar.Transition.pResource = res;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bar.Transition.StateBefore = before;
    bar.Transition.StateAfter = after;
    cl->ResourceBarrier(1, &bar);
}

void CopyRtToReadbackAt(ID3D12GraphicsCommandList* cl, ID3D12Resource* rt, ID3D12Resource* rb,
                        uint64_t rbOffset) {
    TransitionResource(cl, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = rbOffset;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = kRtSize;
    dst.PlacedFootprint.Footprint.Height = kRtSize;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = kRowPitch;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    TransitionResource(cl, rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

void SetupClGfx(ID3D12GraphicsCommandList* cl, void* hostRs, void* meshPso, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvCpu,
                bool bindRtv) {
    mh::track::OnCmdSetRootSignature(cl, true, hostRs);
    cl->SetGraphicsRootSignature(static_cast<ID3D12RootSignature*>(hostRs));
    mh::track::OnCmdSetPso(cl, meshPso);
    cl->SetPipelineState(static_cast<ID3D12PipelineState*>(meshPso));
    if (bindRtv && rtvCpu) cl->OMSetRenderTargets(1, rtvCpu, FALSE, nullptr);
    D3D12_VIEWPORT vp{};
    vp.Width = static_cast<float>(kRtSize);
    vp.Height = static_cast<float>(kRtSize);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    cl->RSSetViewports(1, &vp);
    D3D12_RECT rect{0, 0, static_cast<LONG>(kRtSize), static_cast<LONG>(kRtSize)};
    cl->RSSetScissorRects(1, &rect);
}

void SetGfxConsts4(ID3D12GraphicsCommandList* cl, const UINT vals[4]) {
    cl->SetGraphicsRoot32BitConstants(0, 4, vals, 0);
    mh::track::OnCmdRootConstN(cl, true, 0, 4, vals, 0);
}

void CheckPixelAt(const uint8_t* mapped, uint64_t baseOffset, UINT x, UINT y, UINT er, UINT eg, UINT eb,
                  int tol, const std::string& label) {
    const uint64_t off = baseOffset + static_cast<uint64_t>(y) * kRowPitch + static_cast<uint64_t>(x) * 4u;
    const int r = mapped[off + 0];
    const int g = mapped[off + 1];
    const int b = mapped[off + 2];
    const bool ok = std::abs(r - static_cast<int>(er)) <= tol &&
                    std::abs(g - static_cast<int>(eg)) <= tol && std::abs(b - static_cast<int>(eb)) <= tol;
    if (!ok) {
        char buf[256];
        std::snprintf(buf, sizeof buf, "%s: pixel(%u,%u)=(%d,%d,%d) esperado=(%u,%u,%u) tol=%d", label.c_str(),
                      x, y, r, g, b, er, eg, eb, tol);
        Check(false, buf);
    }
}

// ===========================================================================
// (a) gpu_v0109_scratch_reuse_debug_layer
// ===========================================================================
int RunScratchReuse() {
    const char* testName = "gpu_v0109_scratch_reuse_debug_layer";
    g_failures = 0;
    GpuEnv env;
    if (!SetupEnv(testName, L"reuse", env)) return 0;

    const bool tier0Force = mh::emu::Tier0EnabledForTest();
    std::vector<uint8_t> msDyn, psScratch, msStatic, psStatic;
    std::string derr;
    if (!Compile(kMsDynCounts, L"ms_6_5", msDyn, derr) ||
        !Compile(kPsScratch, L"ps_6_5", psScratch, derr) ||
        !Compile(kMsStaticTopo, L"ms_6_5", msStatic, derr) ||
        !Compile(kPsStaticTopo, L"ps_6_5", psStatic, derr)) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("DXC compile: ") + derr);
        TeardownEnv(env);
        return 1;
    }
    mh::emu::MsMeta meta;
    const bool metaOk = mh::emu::ExtractMsMetaFromDxbc(msDyn.data(), msDyn.size(), meta);
    uint32_t maxPrims = metaOk && meta.shaderMaxPrims >= 4 ? meta.shaderMaxPrims : 128u;
    Check(metaOk, "scratch_reuse: ExtractMsMetaFromDxbc");
    Check(maxPrims >= 4u, "scratch_reuse: max_prims >= 4");

    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        TeardownEnv(env);
        return 1;
    }
    void* meshPso = CreateMeshPso(env.dev2.Get(), hostRs.Get(), msDyn, psScratch, nullptr, "scratch_reuse MS dyn");
    if (!meshPso) {
        TeardownEnv(env);
        return 1;
    }
    const mh::emu::EmuClOps cops = ClOps();

    constexpr size_t kNumDraws = 44;
    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get());
    ComPtr<ID3D12Resource> rb = CreateBuffer(env.dev.Get(), kNumDraws * kRtReadbackBytes,
                                             D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                                             "scratch_reuse rb");
    D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap = CreateRtvHeap(env.dev.Get(), rt.Get(), rtvCpu);
    if (!rt || !rb || !rtvHeap) {
        TeardownEnv(env);
        return 1;
    }

    // Patrones de conteo variable (p=0, p<max, p=max) y colores por draw.
    struct DrawExpect {
        uint32_t p = 0;
        uint32_t v = 0;
        uint32_t r = 0;
        uint32_t g = 0;
    };
    std::vector<DrawExpect> expects(kNumDraws);
    for (size_t i = 0; i < kNumDraws; ++i) {
        DrawExpect e{};
        switch (i % 5u) {
        case 0: e.p = 0; e.v = 4; break;
        case 1: e.p = 1; e.v = 4; break;
        case 2: e.p = maxPrims; e.v = 64; break;
        case 3: e.p = (std::max)(2u, (std::min)(maxPrims / 2u, maxPrims - 1u)); e.v = 64; break;
        default: e.p = maxPrims - 1u; e.v = 64; break;
        }
        e.r = (static_cast<uint32_t>(i) * 17u + 40u) % 255u + 1u;
        e.g = (static_cast<uint32_t>(i) * 29u + 80u) % 255u + 1u;
        expects[i] = e;
    }

    for (int pass = 0; pass < 2; ++pass) {
        const bool fusion = pass == 1;
        const char* label = fusion ? "scratch_reuse_fusion_on" : "scratch_reuse_fusion_off";
        mh::emu::SetBarrierFusionOverrideForTest(fusion ? 1 : 0);
        mh::emu::SetTopoCacheEnabledOverrideForTest(0);
        ComPtr<ID3D12CommandAllocator> alloc = CreateAllocator(env.dev.Get());
        ComPtr<ID3D12GraphicsCommandList6> cl6 = CreateCl6(env.dev.Get(), alloc.Get());
        ComPtr<ID3D12Fence> fence;
        HRESULT hr = env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && fence != nullptr, std::string(label) + ": CreateFence");
        if (!alloc || !cl6 || !fence) {
            TeardownEnv(env);
            return 1;
        }
        ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
        mh::track::OnCmdReset(cl6.Get(), nullptr);
        SetupClGfx(cl, hostRs.Get(), meshPso, &rtvCpu, false);
        cl->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
        for (size_t i = 0; i < kNumDraws; ++i) {
            const DrawExpect& e = expects[i];
            const FLOAT clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            cl->ClearRenderTargetView(rtvCpu, clear, 0, nullptr);
            const UINT vals[4] = {e.p, e.v, e.r, e.g};
            SetGfxConsts4(cl, vals);
            const bool drawn = mh::emu::HandleDispatchMesh(cl6.Get(), 1, 1, 1, cops);
            if (!drawn) {
                char buf[128];
                std::snprintf(buf, sizeof buf, "%s: draw %zu DispatchMesh emulado", label, i);
                Check(false, buf);
                break;
            }
            auto s = mh::track::FindClState(cl);
            if (!s || s->emuScratchState != mh::emu::kEmuScratchRead) {
                Check(false, "scratch_reuse: scratch state termina en kEmuScratchRead");
                break;
            }
            mh::emu::FlushEmuStateIfActive(cl, cops);
            CopyRtToReadbackAt(cl, rt.Get(), rb.Get(), static_cast<uint64_t>(i) * kRtReadbackBytes);
        }
        if (!tier0Force) {
            const auto slots = mh::emu::DebugUploadSlots(cl);
            CheckS(slots.size() == kNumDraws, std::string(label) + ": 44 slots de upload reservados");
            const auto ranges = mh::emu::DebugScratchRanges(env.dev.Get());
            bool hasClRange = false;
            for (const auto& r : ranges) {
                if (r.lo < r.hi) hasClRange = true;
            }
            CheckS(hasClRange, std::string(label) + ": rango scratch real registrado");
        }
        hr = cl->Close();
        CheckS(SUCCEEDED(hr), std::string(label) + ": Close");
        ID3D12CommandList* lists[1] = {static_cast<ID3D12CommandList*>(cl)};
        SubmitLists(env.queue.Get(), lists, 1);
        CheckS(SUCCEEDED(env.queue->Signal(fence.Get(), 1)), std::string(label) + ": Signal");
        CheckS(WaitFence(fence.Get(), 1), std::string(label) + ": fence completa");
        CheckS(SUCCEEDED(env.dev->GetDeviceRemovedReason()), std::string(label) + ": device no removido");
        PrintAndCheckInfoQueue(env.iq.Get(), label);
        void* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(kNumDraws * kRtReadbackBytes)};
        hr = rb->Map(0, &range, &mapped);
        CheckS(SUCCEEDED(hr) && mapped != nullptr, std::string(label) + ": Map readback");
        if (SUCCEEDED(hr) && mapped) {
            const uint8_t* base = static_cast<const uint8_t*>(mapped);
            for (size_t i = 0; i < kNumDraws; ++i) {
                const DrawExpect& e = expects[i];
                const uint64_t off = static_cast<uint64_t>(i) * kRtReadbackBytes;
                char l0[160];
                std::snprintf(l0, sizeof l0, "%s draw %zu p=%u pixel(0,0)", label, i, e.p);
                if (e.p == 0) CheckPixelAt(base, off, 0, 0, 0, 0, 0, 0, l0);
                else CheckPixelAt(base, off, 0, 0, e.r, e.g, 77, 1, l0);
                char l7[160];
                std::snprintf(l7, sizeof l7, "%s draw %zu p=%u pixel(7,7)", label, i, e.p);
                if (e.p < 2) CheckPixelAt(base, off, 7, 7, 0, 0, 0, 0, l7);
                else CheckPixelAt(base, off, 7, 7, e.r, e.g, 77, 1, l7);
            }
            rb->Unmap(0, nullptr);
        }
        mh::emu::OnClReset(cl);
        mh::track::OnCmdDestroyed(cl6.Get());
    }

    // -----------------------------------------------------------------------
    // TopologyCache HIT: solo graphics_state_dirty (compute intacto).
    // -----------------------------------------------------------------------
    {
        mh::emu::SetTopoCacheEnabledOverrideForTest(1);
        mh::emu::SetBarrierFusionOverrideForTest(0);
        ComPtr<ID3D12RootSignature> hostRs2;
        if (!CreateSimpleRootSig(env, hostRs2)) {
            TeardownEnv(env);
            return 1;
        }
        void* topoPso = CreateMeshPso(env.dev2.Get(), hostRs2.Get(), msStatic, psStatic, nullptr,
                                      "topo_hit MS static");
        if (!topoPso) {
            TeardownEnv(env);
            return 1;
        }
        ComPtr<ID3D12CommandAllocator> alloc = CreateAllocator(env.dev.Get());
        ComPtr<ID3D12GraphicsCommandList6> cl6 = CreateCl6(env.dev.Get(), alloc.Get());
        ComPtr<ID3D12Fence> fence;
        HRESULT hr = env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && fence != nullptr, "topo_hit: CreateFence");
        if (!alloc || !cl6 || !fence) {
            TeardownEnv(env);
            return 1;
        }
        ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
        mh::track::OnCmdReset(cl6.Get(), nullptr);
        SetupClGfx(cl, hostRs2.Get(), topoPso, &rtvCpu, false);
        cl->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
        const FLOAT clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        cl->ClearRenderTargetView(rtvCpu, clear, 0, nullptr);
        const UINT zvals[4] = {0, 0, 0, 0};
        SetGfxConsts4(cl, zvals);
        const bool miss = mh::emu::HandleDispatchMesh(cl6.Get(), 1, 1, 1, cops);
        CheckS(miss, "topo_hit: frame1 MISS emulado");
        auto s = mh::track::FindClState(cl);
        Check(s && s->emuScratchState == mh::emu::kEmuScratchRead,
              "topo_hit: miss (compactor) termina scratch READ");
        mh::emu::FlushEmuStateIfActive(cl, cops);
        const bool hit = mh::emu::HandleDispatchMesh(cl6.Get(), 1, 1, 1, cops);
        CheckS(hit, "topo_hit: frame2 HIT emulado");
        s = mh::track::FindClState(cl);
        Check(s && s->graphics_state_dirty, "topo_hit: graphics_state_dirty=true");
        Check(s && !s->compute_state_dirty, "topo_hit: compute_state_dirty=false");
        Check(s && s->emuScratchState == mh::emu::kEmuScratchRead, "topo_hit: HIT deja scratch READ");
        mh::emu::FlushEmuStateIfActive(cl, cops);
        CopyRtToReadbackAt(cl, rt.Get(), rb.Get(), 0);
        hr = cl->Close();
        CheckS(SUCCEEDED(hr), "topo_hit: Close");
        ID3D12CommandList* lists[1] = {static_cast<ID3D12CommandList*>(cl)};
        SubmitLists(env.queue.Get(), lists, 1);
        CheckS(SUCCEEDED(env.queue->Signal(fence.Get(), 1)), "topo_hit: Signal");
        CheckS(WaitFence(fence.Get(), 1), "topo_hit: fence completa");
        PrintAndCheckInfoQueue(env.iq.Get(), "topo_hit");
        void* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(kRtReadbackBytes)};
        hr = rb->Map(0, &range, &mapped);
        CheckS(SUCCEEDED(hr) && mapped != nullptr, "topo_hit: Map readback");
        if (SUCCEEDED(hr) && mapped) {
            CheckPixelAt(static_cast<const uint8_t*>(mapped), 0, 0, 0, 26, 51, 77, 2, "topo_hit pixel");
            rb->Unmap(0, nullptr);
        }
        mh::emu::OnClReset(cl);
        mh::track::OnCmdDestroyed(cl6.Get());

        // Fallo de fence dedicada (override): TopologyCache omitido, hit y miss
        // caen a FAST dinamico sin cachear entradas con lastUsedFence=0.
        if (!tier0Force) {
            mh::emu::SetTopoFenceMissingOverrideForTest(env.dev.Get(), true);
            ComPtr<ID3D12CommandAllocator> nfAlloc = CreateAllocator(env.dev.Get());
            ComPtr<ID3D12GraphicsCommandList6> nfCl6 = CreateCl6(env.dev.Get(), nfAlloc.Get());
            if (nfAlloc && nfCl6) {
                ID3D12GraphicsCommandList* nfCl = static_cast<ID3D12GraphicsCommandList*>(nfCl6.Get());
                mh::track::OnCmdReset(nfCl6.Get(), nullptr);
                SetupClGfx(nfCl, hostRs2.Get(), topoPso, &rtvCpu, true);
                const UINT nfZvals[4] = {0, 0, 0, 0};
                SetGfxConsts4(nfCl, nfZvals);
                const bool nfDrawn = mh::emu::HandleDispatchMesh(nfCl6.Get(), 1, 1, 1, cops);
                CheckS(nfDrawn, "topo_no_fence: DispatchMesh emulado (fallback FAST dinamico)");
                auto nfS = mh::track::FindClState(nfCl);
                Check(nfS && nfS->topoUsed.empty() && nfS->topoCreated.empty(),
                      "topo_no_fence: sin entradas TopologyCache creadas/usadas");
                Check(nfS && nfS->compute_state_dirty && nfS->graphics_state_dirty,
                      "topo_no_fence: cae a FAST dinamico (compute+graphics dirty)");
                mh::emu::FlushEmuStateIfActive(nfCl, cops);
                PrintAndCheckInfoQueue(env.iq.Get(), "topo_no_fence");
                mh::emu::OnClReset(nfCl);
                mh::track::OnCmdDestroyed(nfCl6.Get());
            }
            mh::emu::SetTopoFenceMissingOverrideForTest(env.dev.Get(), false);
        }
    }

    // -----------------------------------------------------------------------
    // SV_CullPrimitive: primitivas culled no dejan residuos.
    // -----------------------------------------------------------------------
    {
        std::vector<uint8_t> msCull;
        std::string cerr;
        bool haveCull = Compile(kMsCull, L"ms_6_6", msCull, cerr);
        if (!haveCull) haveCull = Compile(kMsCull, L"ms_6_5", msCull, cerr);
        if (haveCull) {
            void* cullPso = CreateMeshPso(env.dev2.Get(), hostRs.Get(), msCull, psStatic, nullptr, "cull MS");
            if (cullPso) {
                ComPtr<ID3D12CommandAllocator> alloc = CreateAllocator(env.dev.Get());
                ComPtr<ID3D12GraphicsCommandList6> cl6 = CreateCl6(env.dev.Get(), alloc.Get());
                ComPtr<ID3D12Fence> fence;
                HRESULT chr = env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                   IID_PPV_ARGS(fence.GetAddressOf()));
                CheckS(SUCCEEDED(chr) && fence != nullptr, "cull: CreateFence");
                if (alloc && cl6 && fence) {
                    ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
                    mh::track::OnCmdReset(cl6.Get(), nullptr);
                    SetupClGfx(cl, hostRs.Get(), cullPso, &rtvCpu, false);
                    cl->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
                    const FLOAT clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    cl->ClearRenderTargetView(rtvCpu, clear, 0, nullptr);
                    const UINT zvals[4] = {0, 0, 0, 0};
                    SetGfxConsts4(cl, zvals);
                    const bool drawn = mh::emu::HandleDispatchMesh(cl6.Get(), 1, 1, 1, cops);
                    CheckS(drawn, "cull: DispatchMesh emulado");
                    auto s = mh::track::FindClState(cl);
                    Check(s && s->emuScratchState == mh::emu::kEmuScratchRead, "cull: scratch READ");
                    mh::emu::FlushEmuStateIfActive(cl, cops);
                    CopyRtToReadbackAt(cl, rt.Get(), rb.Get(), 0);
                    CheckS(SUCCEEDED(cl->Close()), "cull: Close");
                    ID3D12CommandList* lists[1] = {static_cast<ID3D12CommandList*>(cl)};
                    SubmitLists(env.queue.Get(), lists, 1);
                    CheckS(SUCCEEDED(env.queue->Signal(fence.Get(), 1)), "cull: Signal");
                    CheckS(WaitFence(fence.Get(), 1), "cull: fence completa");
                    PrintAndCheckInfoQueue(env.iq.Get(), "cull");
                    void* mapped = nullptr;
                    D3D12_RANGE range{0, static_cast<SIZE_T>(kRtReadbackBytes)};
                    chr = rb->Map(0, &range, &mapped);
                    CheckS(SUCCEEDED(chr) && mapped != nullptr, "cull: Map readback");
                    if (SUCCEEDED(chr) && mapped) {
                        const uint8_t* base = static_cast<const uint8_t*>(mapped);
                        CheckPixelAt(base, 0, 0, 0, 26, 51, 77, 2, "cull: pixel(0,0) visible");
                        CheckPixelAt(base, 0, 7, 7, 0, 0, 0, 0, "cull: pixel(7,7) culled sin residuo");
                        rb->Unmap(0, nullptr);
                    }
                    mh::emu::OnClReset(cl);
                    mh::track::OnCmdDestroyed(cl6.Get());
                }
            }
        } else {
            std::printf("%s: INFO SV_CullPrimitive no compilable por DXC (%s); subcaso omitido\n",
                        testName, cerr.c_str());
        }
    }

    mh::emu::SetBarrierFusionOverrideForTest(-1);
    mh::emu::SetTopoCacheEnabledOverrideForTest(-1);
    const int fails = g_failures;
    TeardownEnv(env);
    if (fails == 0) {
        std::printf("%s: OK (draws=%zu max_prims=%u passes=2+topo_hit infoqueue_errors=0 warnings=0)\n",
                    testName, kNumDraws, static_cast<unsigned>(maxPrims));
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, fails);
    return 1;
}

// ===========================================================================
// (b) gpu_v0109_parallel_cl_scratch_debug_layer
// ===========================================================================
struct SpinBarrier {
    std::atomic<int> arrived{0};
    std::atomic<int> generation{0};
    explicit SpinBarrier(int parties) : parties_(parties) {}
    void wait() {
        const int gen = generation.load(std::memory_order_acquire);
        if (arrived.fetch_add(1, std::memory_order_acq_rel) + 1 == parties_) {
            arrived.store(0, std::memory_order_release);
            generation.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        while (generation.load(std::memory_order_acquire) == gen) std::this_thread::yield();
    }
    int parties_;
};

void CheckDisjointDiag(GpuEnv& env, void* cl0, void* cl1, const char* label) {
    if (mh::emu::Tier0EnabledForTest()) return;
    const auto ranges = mh::emu::DebugScratchRanges(env.dev.Get());
    std::vector<uint64_t> clIds;
    for (const auto& r : ranges) clIds.push_back(r.clId);
    std::sort(clIds.begin(), clIds.end());
    clIds.erase(std::unique(clIds.begin(), clIds.end()), clIds.end());
    CheckS(clIds.size() == 2u, std::string(label) + ": scratch owners de exactamente 2 CLs");
    for (size_t i = 0; i < ranges.size(); ++i) {
        for (size_t j = i + 1; j < ranges.size(); ++j) {
            if (ranges[i].clId == ranges[j].clId) continue;
            const bool overlap = ranges[i].lo < ranges[j].hi && ranges[j].lo < ranges[i].hi;
            CheckS(!overlap, std::string(label) + ": 0 solape de rangos scratch entre CLs");
        }
    }
    const auto s0 = mh::emu::DebugUploadSlots(cl0);
    const auto s1 = mh::emu::DebugUploadSlots(cl1);
    CheckS(!s0.empty() && !s1.empty(), std::string(label) + ": upload slots reservados en ambos CLs");
    for (const auto& a : s0) {
        for (const auto& b : s1) {
            CheckS(a.first != b.first, std::string(label) + ": upload ring slot no compartido entre CLs");
        }
    }
}

int RunParallelCl() {
    const char* testName = "gpu_v0109_parallel_cl_scratch_debug_layer";
    g_failures = 0;
    GpuEnv env;
    if (!SetupEnv(testName, L"parallel", env)) return 0;

    std::vector<uint8_t> msBytes, psBytes;
    std::string derr;
    if (!Compile(kMsParallel, L"ms_6_5", msBytes, derr) || !Compile(kPsColor, L"ps_6_5", psBytes, derr)) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("DXC compile: ") + derr);
        TeardownEnv(env);
        return 1;
    }
    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        TeardownEnv(env);
        return 1;
    }
    void* meshPso = CreateMeshPso(env.dev2.Get(), hostRs.Get(), msBytes, psBytes, nullptr, "parallel MS");
    if (!meshPso) {
        TeardownEnv(env);
        return 1;
    }
    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    mh::emu::SetBarrierFusionOverrideForTest(1);
    const mh::emu::EmuClOps cops = ClOps();

    constexpr size_t kDrawsPerCl = 44;
    ComPtr<ID3D12Resource> rt0 = CreateTexRt(env.dev.Get());
    ComPtr<ID3D12Resource> rt1 = CreateTexRt(env.dev.Get());
    D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu[2];
    ComPtr<ID3D12DescriptorHeap> rtvHeap0 = CreateRtvHeap(env.dev.Get(), rt0.Get(), rtvCpu[0]);
    ComPtr<ID3D12DescriptorHeap> rtvHeap1 = CreateRtvHeap(env.dev.Get(), rt1.Get(), rtvCpu[1]);
    ComPtr<ID3D12Resource> rb = CreateBuffer(env.dev.Get(), 2 * kRtReadbackBytes,
                                             D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                                             "parallel rb");
    ComPtr<ID3D12CommandAllocator> alloc0 = CreateAllocator(env.dev.Get());
    ComPtr<ID3D12CommandAllocator> alloc1 = CreateAllocator(env.dev.Get());
    ComPtr<ID3D12GraphicsCommandList6> cl6[2] = {CreateCl6(env.dev.Get(), alloc0.Get()),
                                                 CreateCl6(env.dev.Get(), alloc1.Get())};
    ComPtr<ID3D12Fence> fence;
    HRESULT hr = env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && fence != nullptr, "parallel: CreateFence");
    if (!rt0 || !rt1 || !rtvHeap0 || !rtvHeap1 || !rb || !alloc0 || !alloc1 || !cl6[0] || !cl6[1] || !fence) {
        TeardownEnv(env);
        return 1;
    }
    ID3D12Resource* rts[2] = {rt0.Get(), rt1.Get()};
    ID3D12CommandAllocator* allocs[2] = {alloc0.Get(), alloc1.Get()};
    const uint32_t colors[2][2] = {{200, 40}, {40, 200}};

    auto recordFrame = [&](int frame) {
        for (int idx = 0; idx < 2; ++idx) {
            if (frame > 0) {
                const HRESULT ar = allocs[idx]->Reset();
                const HRESULT cr = cl6[idx]->Reset(allocs[idx], nullptr);
                CheckS(SUCCEEDED(ar) && SUCCEEDED(cr), "parallel: alloc/CL Reset frame1");
            }
            ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6[idx].Get());
            if (frame > 0) mh::emu::OnClReset(gcl);
            mh::track::OnCmdReset(cl6[idx].Get(), nullptr);
        }
        SpinBarrier barrier(2);
        std::atomic<bool> threadFail[2] = {{false}, {false}};
        std::thread threads[2];
        for (int idx = 0; idx < 2; ++idx) {
            threads[idx] = std::thread([&, idx]() {
                ID3D12GraphicsCommandList6* c6 = cl6[idx].Get();
                ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(c6);
                SetupClGfx(gcl, hostRs.Get(), meshPso, &rtvCpu[idx], true);
                const FLOAT clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                gcl->ClearRenderTargetView(rtvCpu[idx], clear, 0, nullptr);
                const uint32_t r = colors[idx][0];
                const uint32_t gr = colors[idx][1];
                for (size_t d = 0; d < kDrawsPerCl; ++d) {
                    barrier.wait();
                    const UINT vals[4] = {r, gr, static_cast<UINT>(d & 0xffu), 0};
                    SetGfxConsts4(gcl, vals);
                    const bool drawn = mh::emu::HandleDispatchMesh(c6, 1, 1, 1, cops);
                    if (!drawn) {
                        threadFail[idx].store(true, std::memory_order_relaxed);
                    }
                    barrier.wait();
                }
            });
        }
        for (int idx = 0; idx < 2; ++idx) threads[idx].join();
        CheckS(!threadFail[0].load() && !threadFail[1].load(), "parallel: todos los DispatchMesh emulados");
        for (int idx = 0; idx < 2; ++idx) {
            ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6[idx].Get());
            mh::emu::FlushEmuStateIfActive(gcl, cops);
            auto s = mh::track::FindClState(gcl);
            CheckS(s && s->emuScratchState == mh::emu::kEmuScratchRead,
                   "parallel: scratch state READ tras flush");
            CopyRtToReadbackAt(gcl, rts[idx], rb.Get(), static_cast<uint64_t>(idx) * kRtReadbackBytes);
            CheckS(SUCCEEDED(cl6[idx]->Close()), "parallel: Close");
        }
    };

    auto verifyFramePixels = [&](int frame) {
        void* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(2 * kRtReadbackBytes)};
        HRESULT mhr = rb->Map(0, &range, &mapped);
        CheckS(SUCCEEDED(mhr) && mapped != nullptr, "parallel: Map readback");
        if (SUCCEEDED(mhr) && mapped) {
            const uint8_t* base = static_cast<const uint8_t*>(mapped);
            for (int idx = 0; idx < 2; ++idx) {
                char label[128];
                std::snprintf(label, sizeof label, "parallel frame %d CL %d pixel(0,0)", frame, idx);
                CheckPixelAt(base, static_cast<uint64_t>(idx) * kRtReadbackBytes, 0, 0, colors[idx][0],
                             colors[idx][1], 77, 1, label);
            }
            rb->Unmap(0, nullptr);
        }
    };

    for (int frame = 0; frame < 2; ++frame) {
        recordFrame(frame);
        char label[96];
        std::snprintf(label, sizeof label, "parallel_frame%d", frame);
        CheckDisjointDiag(env, cl6[0].Get(), cl6[1].Get(), label);
        ID3D12CommandList* lists[2] = {static_cast<ID3D12CommandList*>(cl6[0].Get()),
                                       static_cast<ID3D12CommandList*>(cl6[1].Get())};
        if (frame == 1) {
            lists[0] = static_cast<ID3D12CommandList*>(cl6[1].Get());
            lists[1] = static_cast<ID3D12CommandList*>(cl6[0].Get());
        }
        SubmitLists(env.queue.Get(), lists, 2);
        const uint64_t fv = static_cast<uint64_t>(frame + 1);
        CheckS(SUCCEEDED(env.queue->Signal(fence.Get(), fv)), "parallel: Signal");
        CheckS(WaitFence(fence.Get(), fv), "parallel: fence completa");
        CheckS(SUCCEEDED(env.dev->GetDeviceRemovedReason()), "parallel: device no removido");
        PrintAndCheckInfoQueue(env.iq.Get(), label);
        verifyFramePixels(frame);
    }

    for (int idx = 0; idx < 2; ++idx) {
        ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6[idx].Get());
        mh::emu::OnClReset(gcl);
        mh::track::OnCmdDestroyed(cl6[idx].Get());
    }
    mh::emu::SetBarrierFusionOverrideForTest(-1);
    mh::emu::SetTopoCacheEnabledOverrideForTest(-1);
    const int fails = g_failures;
    TeardownEnv(env);
    if (fails == 0) {
        std::printf("%s: OK (cl_draws=%zux2 frames=2 order=normal+reversed infoqueue_errors=0 warnings=0)\n",
                    testName, kDrawsPerCl);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, fails);
    return 1;
}

// ===========================================================================
// (c) gpu_v0109_as_and_non_as_same_cl_debug_layer
// ===========================================================================
int RunAsNonAsSameCl() {
    const char* testName = "gpu_v0109_as_and_non_as_same_cl_debug_layer";
    g_failures = 0;
    GpuEnv env;
    if (!SetupEnv(testName, L"asnonas", env)) return 0;

    std::vector<uint8_t> psBytes, asBytes, msAsBytes, msFastBytes, msLineBytes;
    std::string derr;
    if (!Compile(kPsColor, L"ps_6_5", psBytes, derr) ||
        !Compile(kAsSrc, L"as_6_5", asBytes, derr) ||
        !Compile(kMsAs, L"ms_6_5", msAsBytes, derr) ||
        !Compile(kMsNonAs, L"ms_6_5", msFastBytes, derr) ||
        !Compile(kMsLine, L"ms_6_5", msLineBytes, derr)) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("DXC compile: ") + derr);
        TeardownEnv(env);
        return 1;
    }
    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        TeardownEnv(env);
        return 1;
    }
    void* psoAs = CreateMeshPso(env.dev2.Get(), hostRs.Get(), msAsBytes, psBytes, &asBytes, "asnonas PSO AS+MS");
    void* psoFast = CreateMeshPso(env.dev2.Get(), hostRs.Get(), msFastBytes, psBytes, nullptr, "asnonas PSO FAST");
    void* psoLine = CreateMeshPso(env.dev2.Get(), hostRs.Get(), msLineBytes, psBytes, nullptr, "asnonas PSO LINE");
    if (!psoAs || !psoFast || !psoLine) {
        TeardownEnv(env);
        return 1;
    }
    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    mh::emu::SetBarrierFusionOverrideForTest(1);
    const mh::emu::EmuClOps cops = ClOps();

    constexpr size_t kNumDraws = 40;
    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get());
    ComPtr<ID3D12Resource> rb = CreateBuffer(env.dev.Get(), kNumDraws * kRtReadbackBytes,
                                             D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                                             "asnonas rb");
    D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap = CreateRtvHeap(env.dev.Get(), rt.Get(), rtvCpu);
    ComPtr<ID3D12CommandAllocator> alloc = CreateAllocator(env.dev.Get());
    ComPtr<ID3D12GraphicsCommandList6> cl6 = CreateCl6(env.dev.Get(), alloc.Get());
    ComPtr<ID3D12Fence> fence;
    HRESULT hr = env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && fence != nullptr, "asnonas: CreateFence");
    if (!rt || !rb || !rtvHeap || !alloc || !cl6 || !fence) {
        TeardownEnv(env);
        return 1;
    }
    ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
    mh::track::OnCmdReset(cl6.Get(), nullptr);
    mh::track::OnCmdSetRootSignature(cl, true, hostRs.Get());
    cl->SetGraphicsRootSignature(hostRs.Get());
    cl->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
    D3D12_VIEWPORT vp{};
    vp.Width = static_cast<float>(kRtSize);
    vp.Height = static_cast<float>(kRtSize);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    cl->RSSetViewports(1, &vp);
    D3D12_RECT scissor{0, 0, static_cast<LONG>(kRtSize), static_cast<LONG>(kRtSize)};
    cl->RSSetScissorRects(1, &scissor);

    struct DrawExp {
        uint8_t kind = 0;  // 0 AS, 1 FAST, 2 LINE
        uint32_t r = 0;
        uint32_t g = 0;
    };
    std::vector<DrawExp> expects(kNumDraws);
    size_t emulatedCount = 0;
    for (size_t i = 0; i < kNumDraws; ++i) {
        DrawExp e{};
        void* pso = nullptr;
        const size_t mod = i % 6u;
        if (mod == 0 || mod == 1 || mod == 4) {
            e.kind = 0;
            pso = psoAs;
        } else if (mod == 2 || mod == 5) {
            e.kind = 1;
            e.r = (static_cast<uint32_t>(i) * 13u + 50u) % 255u + 1u;
            e.g = (static_cast<uint32_t>(i) * 23u + 90u) % 255u + 1u;
            pso = psoFast;
        } else {
            e.kind = 2;
            pso = psoLine;
        }
        expects[i] = e;
        const FLOAT clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        cl->ClearRenderTargetView(rtvCpu, clear, 0, nullptr);
        mh::track::OnCmdSetPso(cl, pso);
        cl->SetPipelineState(static_cast<ID3D12PipelineState*>(pso));
        const UINT vals[4] = {e.r, e.g, 0, 0};
        SetGfxConsts4(cl, vals);
        const bool drawn = mh::emu::HandleDispatchMesh(cl6.Get(), 1, 1, 1, cops);
        if (!drawn) {
            char buf[128];
            std::snprintf(buf, sizeof buf, "asnonas: draw %zu (kind=%u) DispatchMesh emulado", i,
                          static_cast<unsigned>(e.kind));
            Check(false, buf);
            break;
        }
        ++emulatedCount;
        auto s = mh::track::FindClState(cl);
        if (!s || s->emuScratchState != mh::emu::kEmuScratchRead) {
            Check(false, "asnonas: scratch state termina kEmuScratchRead");
            break;
        }
        mh::emu::FlushEmuStateIfActive(cl, cops);
        CopyRtToReadbackAt(cl, rt.Get(), rb.Get(), static_cast<uint64_t>(i) * kRtReadbackBytes);
    }
    CheckS(emulatedCount == kNumDraws, "asnonas: emulated=40");
    CheckS(SUCCEEDED(cl->Close()), "asnonas: Close");
    ID3D12CommandList* lists[1] = {static_cast<ID3D12CommandList*>(cl)};
    SubmitLists(env.queue.Get(), lists, 1);
    CheckS(SUCCEEDED(env.queue->Signal(fence.Get(), 1)), "asnonas: Signal");
    CheckS(WaitFence(fence.Get(), 1), "asnonas: fence completa");
    CheckS(SUCCEEDED(env.dev->GetDeviceRemovedReason()), "asnonas: device no removido");
    PrintAndCheckInfoQueue(env.iq.Get(), "asnonas");
    void* mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(kNumDraws * kRtReadbackBytes)};
    hr = rb->Map(0, &range, &mapped);
    CheckS(SUCCEEDED(hr) && mapped != nullptr, "asnonas: Map readback");
    if (SUCCEEDED(hr) && mapped) {
        const uint8_t* base = static_cast<const uint8_t*>(mapped);
        for (size_t i = 0; i < kNumDraws; ++i) {
            const DrawExp& e = expects[i];
            const uint64_t off = static_cast<uint64_t>(i) * kRtReadbackBytes;
            if (e.kind == 0) {
                char l0[128];
                std::snprintf(l0, sizeof l0, "asnonas draw %zu AS+MS pixel(0,0)", i);
                CheckPixelAt(base, off, 0, 0, 204, 51, 77, 1, l0);
                char l7[128];
                std::snprintf(l7, sizeof l7, "asnonas draw %zu AS+MS pixel(7,7)", i);
                CheckPixelAt(base, off, 7, 7, 0, 0, 0, 0, l7);
            } else if (e.kind == 1) {
                char l0[128];
                std::snprintf(l0, sizeof l0, "asnonas draw %zu FAST pixel(0,0)", i);
                CheckPixelAt(base, off, 0, 0, e.r, e.g, 77, 1, l0);
                char l7[128];
                std::snprintf(l7, sizeof l7, "asnonas draw %zu FAST pixel(7,7)", i);
                CheckPixelAt(base, off, 7, 7, e.r, e.g, 77, 1, l7);
            }
        }
        rb->Unmap(0, nullptr);
    }
    mh::emu::OnClReset(cl);
    mh::track::OnCmdDestroyed(cl6.Get());
    mh::emu::SetBarrierFusionOverrideForTest(-1);
    mh::emu::SetTopoCacheEnabledOverrideForTest(-1);
    const int fails = g_failures;
    TeardownEnv(env);
    if (fails == 0) {
        std::printf("%s: OK (draws=%zu emulated=%zu skipped=0 infoqueue_errors=0 warnings=0)\n", testName,
                    kNumDraws, emulatedCount);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, fails);
    return 1;
}

// ===========================================================================
// (d) gpu_v0109_tier0_upload_reset_debug_layer: MESH_HYBRID_TIER0=force con
//     off_is_cbv (root sig compacta 54 DW) reserva slots del upload ring en la
//     ruta Tier-0 directa; Reset/Destroy/Close+Reset deben liberarlos porque
//     emuDevice quedo fijado en la CL.
// ===========================================================================
int RunTier0UploadReset() {
    const char* testName = "gpu_v0109_tier0_upload_reset_debug_layer";
    g_failures = 0;
    SetEnvironmentVariableW(L"MESH_HYBRID_TIER0", L"force");
    GpuEnv env;
    if (!SetupEnv(testName, L"tier0up", env)) return 0;

    std::vector<uint8_t> msStatic, psStatic;
    std::string derr;
    if (!Compile(kMsStaticTopo, L"ms_6_5", msStatic, derr) ||
        !Compile(kPsStaticTopo, L"ps_6_5", psStatic, derr)) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("tier0 upload: DXC compile: ") + derr);
        TeardownEnv(env);
        return 1;
    }
    ComPtr<ID3D12RootSignature> hostRs;
    bool offIsCbv = false;
    if (!CreateCompactRootSig(env, hostRs, offIsCbv)) {
        TeardownEnv(env);
        return 1;
    }
    void* meshPso = CreateMeshPso(env.dev2.Get(), hostRs.Get(), msStatic, psStatic, nullptr,
                                  "tier0up MS static");
    if (!meshPso) {
        TeardownEnv(env);
        return 1;
    }
    const mh::emu::EmuClOps cops = ClOps();
    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get());
    ComPtr<ID3D12Resource> rb = CreateBuffer(env.dev.Get(), kRtReadbackBytes, D3D12_HEAP_TYPE_READBACK,
                                             D3D12_RESOURCE_STATE_COPY_DEST, "tier0up rb");
    D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap = CreateRtvHeap(env.dev.Get(), rt.Get(), rtvCpu);
    ComPtr<ID3D12CommandAllocator> alloc = CreateAllocator(env.dev.Get());
    ComPtr<ID3D12GraphicsCommandList6> cl6 = CreateCl6(env.dev.Get(), alloc.Get());
    if (!rt || !rb || !rtvHeap || !alloc || !cl6) {
        TeardownEnv(env);
        return 1;
    }
    ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
    for (int round = 0; round < 3; ++round) {
        mh::track::OnCmdReset(cl6.Get(), nullptr);
        SetupClGfx(cl, hostRs.Get(), meshPso, &rtvCpu, true);
        const bool drawn = mh::emu::HandleDispatchMesh(cl6.Get(), 1, 1, 1, cops);
        CheckS(drawn, "tier0 upload: DispatchMesh Tier-0 emulado");
        auto s = mh::track::FindClState(cl);
        Check(s && s->emuDevice != nullptr, "tier0 upload: emuDevice asignado antes de reservar");
        Check(s && !s->compute_state_dirty && s->graphics_state_dirty && s->emuBoundComputeRs == nullptr,
              "tier0 upload: ruta Tier-0 directa (solo graphics dirty, sin compute RS)");
        const auto slots = mh::emu::DebugUploadSlots(cl);
        Check(!slots.empty(), "tier0 upload: slots del upload ring reservados");
        Check(mh::emu::DebugUploadRingReservedCount(env.dev.Get()) >= 1u,
              "tier0 upload: ring con slots reservados");
        if (round == 0) {
            mh::emu::OnClReset(cl);
            Check(mh::emu::DebugUploadRingReservedCount(env.dev.Get()) == 0u,
                  "tier0 upload: OnClReset libera slots reservados");
            Check(mh::emu::DebugUploadSlots(cl).empty(), "tier0 upload: OnClReset limpia slots de la CL");
        } else if (round == 1) {
            mh::track::OnCmdClose(cl6.Get());
            Check(!mh::emu::DebugUploadSlots(cl).empty(),
                  "tier0 upload: Close conserva slots hasta submission/Reset");
            mh::emu::OnClReset(cl);
            Check(mh::emu::DebugUploadRingReservedCount(env.dev.Get()) == 0u,
                  "tier0 upload: Close+Reset libera slots");
        } else {
            mh::emu::OnClDestroyed(cl);
            Check(mh::emu::DebugUploadRingReservedCount(env.dev.Get()) == 0u,
                  "tier0 upload: OnClDestroyed libera slots reservados");
        }
        Check(mh::emu::DebugUploadSlots(cl).empty(), "tier0 upload: slots CL vacios tras cleanup");
    }
    // Cerrar la CL real para no dejar grabaciones abiertas al destruir.
    if (cl->Close() != S_OK) Check(false, "tier0 upload: Close real S_OK");
    PrintAndCheckInfoQueue(env.iq.Get(), "tier0_upload_reset");
    mh::track::OnCmdDestroyed(cl6.Get());
    const int fails = g_failures;
    TeardownEnv(env);
    if (fails == 0) {
        std::printf("%s: OK (tier0_force=1 off_is_cbv=%d slots_liberados=3 infoqueue_errors=0 warnings=0)\n",
                    testName, offIsCbv ? 1 : 0);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, fails);
    return 1;
}

}  // namespace

int test_v0109_gpu_scratch_reuse_main() { return RunScratchReuse(); }
int test_v0109_gpu_parallel_cl_scratch_main() { return RunParallelCl(); }
int test_v0109_gpu_as_non_as_same_cl_main() { return RunAsNonAsSameCl(); }
int test_v0109_gpu_tier0_upload_reset_main() { return RunTier0UploadReset(); }
