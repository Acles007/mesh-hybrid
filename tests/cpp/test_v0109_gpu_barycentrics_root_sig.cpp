// Test GPU real con Debug Layer para Hotfix v0.10.9 (Bloque 1):
//  (a) PS sintetico con SV_Barycentrics NO usado (DXC ps_6_6) sobre device
//      forzado sin soporte barycentrics (override de test): el proxy sanitiza
//      el bytecode (cache global por fast_hash64 del PS original), crea el PSO
//      emulado y un DispatchMesh con root signature de 63 DW (17 params)
//      renderiza leyendo b0 (param0 MESH->CBV en GFX, param8 PIXEL constants).
//  (b) PS sintetico con SV_Barycentrics USADO: no se sanitiza (warn-once);
//      la creacion del PSO es dependiente del dispositivo (si soporta
//      barycentrics debe devolver S_OK con InfoQueue 0/0).
//  - InfoQueue 0 errores / 0 warnings; sin driver_pso_failure.
//  - SKIP limpio exit 0 sin D3D12/Debug Layer/InfoQueue/DXC.
#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../../src/dxil/dxc_com.h"
#include "../../src/dxil/ps_sanitize.h"
#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/log.h"
#include "../../src/proxy/stream.h"
#include "../../src/proxy/track.h"

using Microsoft::WRL::ComPtr;

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0109_gpu: %s\n", what);
        ++g_failures;
    }
}

void CheckS(bool cond, const std::string& what) { Check(cond, what.c_str()); }

constexpr UINT kRtSize = 8;
constexpr UINT kReadbackRowPitch = 256;
constexpr UINT64 kReadbackBytes = static_cast<UINT64>(kReadbackRowPitch) * kRtSize;

const char* kMsRoots = R"HLSL(
cbuffer Root : register(b0) {
    uint4 c0; uint4 c1; uint4 c2; uint4 c3; uint4 c4;
};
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
        v.nrm = float3((c0.x & 255u) / 255.0, 0.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 126) {
        uint pair = gtid & 1u;
        tris[gtid] = (pair == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kPsBaryUnused = R"HLSL(
cbuffer Root : register(b0) {
    uint4 c0; uint4 c1; uint4 c2; uint4 c3; uint4 c4;
};
struct PSIn {
    float4 pos : SV_Position;
    float3 nrm : NORMAL;
    float3 bary : SV_Barycentrics;
};
float4 main(PSIn i) : SV_Target {
    return float4(i.nrm.r, (c1.y & 255u) / 255.0, (c2.z & 255u) / 255.0, 1.0);
}
)HLSL";

const char* kPsBaryUsed = R"HLSL(
struct PSIn {
    float4 pos : SV_Position;
    float3 nrm : NORMAL;
    float3 bary : SV_Barycentrics;
};
float4 main(PSIn i) : SV_Target { return float4(i.bary, 1.0); }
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

D3D12_RT_FORMAT_ARRAY DefaultRtFormats() {
    D3D12_RT_FORMAT_ARRAY rtf{};
    rtf.NumRenderTargets = 1;
    rtf.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    return rtf;
}

std::string ReadAllFile(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

size_t CountSubstr(const std::string& hay, const char* needle) {
    size_t count = 0;
    const std::string n(needle);
    if (n.empty()) return 0;
    size_t pos = 0;
    while ((pos = hay.find(n, pos)) != std::string::npos) {
        ++count;
        pos += n.size();
    }
    return count;
}

void CheckInfoQueue(ID3D12InfoQueue* iq, const char* label) {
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
            std::fprintf(stderr, "[v0109-gpu] %s severity=%d id=%d desc=%s\n", label, sev,
                         static_cast<int>(msg->ID), desc.c_str());
        }
        if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) ++errors;
        else if (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) ++warnings;
    }
    CheckS(errors == 0, std::string("v0109 (") + label + "): InfoQueue 0 errores");
    CheckS(warnings == 0, std::string("v0109 (") + label + "): InfoQueue 0 warnings");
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

D3D12_ROOT_PARAMETER1 ConstParam(UINT reg, UINT numDwords, D3D12_SHADER_VISIBILITY vis) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants.ShaderRegister = reg;
    p.Constants.RegisterSpace = 0;
    p.Constants.Num32BitValues = numDwords;
    p.ShaderVisibility = vis;
    return p;
}

D3D12_ROOT_PARAMETER1 CbvParam(UINT reg, D3D12_SHADER_VISIBILITY vis) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p.Descriptor.ShaderRegister = reg;
    p.Descriptor.RegisterSpace = 0;
    p.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
    p.ShaderVisibility = vis;
    return p;
}

D3D12_ROOT_PARAMETER1 TableParam(UINT reg, D3D12_SHADER_VISIBILITY vis,
                                 std::vector<D3D12_DESCRIPTOR_RANGE1>& ranges) {
    D3D12_DESCRIPTOR_RANGE1 r{};
    r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    r.NumDescriptors = 1;
    r.BaseShaderRegister = reg;
    r.RegisterSpace = 0;
    r.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
    r.OffsetInDescriptorsFromTableStart = 0;
    ranges.push_back(r);
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p.DescriptorTable.NumDescriptorRanges = 1;
    p.DescriptorTable.pDescriptorRanges = &ranges.back();
    p.ShaderVisibility = vis;
    return p;
}

std::vector<D3D12_ROOT_PARAMETER1> Make63DwParams(std::vector<D3D12_DESCRIPTOR_RANGE1>& ranges) {
    ranges.reserve(8);
    std::vector<D3D12_ROOT_PARAMETER1> params;
    const D3D12_SHADER_VISIBILITY kMesh = D3D12_SHADER_VISIBILITY_MESH;
    const D3D12_SHADER_VISIBILITY kPix = D3D12_SHADER_VISIBILITY_PIXEL;
    // MESH params 0..7: coste 20 + 2 + 6 = 28.
    params.push_back(ConstParam(0, 20, kMesh));
    params.push_back(CbvParam(1, kMesh));
    for (UINT r = 0; r < 6u; ++r) params.push_back(TableParam(r, kMesh, ranges));
    // PIXEL params 8..16: coste 20 + 14 + 1 = 35.
    params.push_back(ConstParam(0, 20, kPix));
    for (UINT r = 1; r < 8u; ++r) params.push_back(CbvParam(r, kPix));
    params.push_back(TableParam(0, kPix, ranges));
    return params;
}

bool SerializeRs(PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize,
                 const std::vector<D3D12_ROOT_PARAMETER1>& params, uint32_t flags,
                 std::vector<uint8_t>& out) {
    out.clear();
    if (!serialize) return false;
    D3D12_ROOT_SIGNATURE_DESC1 d1{};
    d1.NumParameters = static_cast<UINT>(params.size());
    d1.pParameters = params.data();
    d1.NumStaticSamplers = 0;
    d1.pStaticSamplers = nullptr;
    d1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(flags);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = d1;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = serialize(&vd, &blob, &err);
    if (err) err->Release();
    if (FAILED(hr) || !blob) {
        if (blob) blob->Release();
        return false;
    }
    const void* p = blob->GetBufferPointer();
    const SIZE_T n = blob->GetBufferSize();
    if (p && n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        out.assign(b, b + n);
    }
    blob->Release();
    return !out.empty();
}

HRESULT CreateMeshPso(ID3D12Device2* dev2, ID3D12RootSignature* rs, const std::vector<uint8_t>& ms,
                      const std::vector<uint8_t>& ps, void** outPso) {
    *outPso = nullptr;
    std::vector<char> stream;
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, DefaultRasterizer());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, DefaultDepthDisabled());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, DefaultRtFormats());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
    D3D12_SHADER_BYTECODE msBc{ms.data(), ms.size()};
    D3D12_SHADER_BYTECODE psBc{ps.data(), ps.size()};
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, msBc);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
    D3D12_PIPELINE_STATE_STREAM_DESC sd{};
    sd.SizeInBytes = stream.size();
    sd.pPipelineStateSubobjectStream = stream.data();
    mh::StreamView sv(&sd);
    CheckS(sv.ok, "v0109: StreamView mesh parsea");
    if (!sv.ok) return E_INVALIDARG;
    const mh::emu::EmuDeviceOps devOps = DeviceOps();
    return mh::emu::HandleCreateMeshPipelineState(dev2, sv, &sd, __uuidof(ID3D12PipelineState), outPso,
                                                  devOps);
}

ComPtr<ID3D12Resource> CreateBufferResource(ID3D12Device* dev, UINT64 size, D3D12_HEAP_TYPE heap,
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
    if (FAILED(hr) || !res) {
        CheckS(false, std::string("v0109: CreateCommittedResource ") + label);
        return nullptr;
    }
    return res;
}

ComPtr<ID3D12Resource> CreateTexture2dRt(ID3D12Device* dev) {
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
    cv.Color[0] = 0.0f;
    cv.Color[1] = 0.0f;
    cv.Color[2] = 0.0f;
    cv.Color[3] = 0.0f;
    ComPtr<ID3D12Resource> res;
    const HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                    IID_PPV_ARGS(res.GetAddressOf()));
    if (FAILED(hr) || !res) {
        Check(false, "v0109: CreateCommittedResource RT");
        return nullptr;
    }
    return res;
}

void BindGfxConsts(ID3D12GraphicsCommandList* cl, UINT idx, const UINT* vals, UINT num) {
    const uintptr_t clAddr = reinterpret_cast<uintptr_t>(cl);
    mh::emu::TraceHostRootParam(true, idx, "SetRoot32BitConstants", clAddr);
    cl->SetGraphicsRoot32BitConstants(idx, num, vals, 0);
    mh::track::OnCmdRootConstN(cl, true, idx, num, vals, 0);
}

void ClearEnv() {
    static const wchar_t* kVars[] = {
        L"MESH_HYBRID_CACHE_DIR",      L"MESH_HYBRID_LOG_DIR",
        L"MESH_HYBRID_CAPTURE",        L"MESH_HYBRID_BARRIER_FUSION",
        L"MESH_HYBRID_TOPO_CACHE",     L"MESH_HYBRID_TOPO_CACHE_MB",
        L"MESH_HYBRID_AUTO_FAST",      L"MESH_HYBRID_NO_PSO_CACHE",
        L"MESH_HYBRID_TRACE_ROOTS",    L"MESH_HYBRID_REGISTRY",
    };
    for (const wchar_t* v : kVars) SetEnvironmentVariableW(v, nullptr);
    mh::emu::ResetTraceRootsStateForTest();
}

int RunGpuTest() {
    const char* testName = "test_v0109_gpu_barycentrics_root_sig";
#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC) || \
    !defined(MESH_HYBRID_TEST_HOOK_API)
    std::printf("%s: SKIP (built sin DXIL/DXC/test hooks)\n", testName);
    return 0;
#else
    g_failures = 0;

    // Compilar shaders sinteticos (SKIP limpio si no hay DXC).
    std::vector<uint8_t> msBlob, psUnusedBlob, psUsedBlob;
    std::string dxcErr;
    bool compiled = mh::dxil::dxc::CompileHlsl(kMsRoots, L"ms_6_5", &msBlob, &dxcErr) == 0;
    if (compiled) compiled = mh::dxil::dxc::CompileHlsl(kPsBaryUnused, L"ps_6_6", &psUnusedBlob, &dxcErr) == 0;
    if (compiled) compiled = mh::dxil::dxc::CompileHlsl(kPsBaryUsed, L"ps_6_6", &psUsedBlob, &dxcErr) == 0;
    if (!compiled) {
        std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, dxcErr.c_str());
        return 0;
    }
    if (msBlob.empty() || psUnusedBlob.empty() || psUsedBlob.empty()) {
        std::printf("%s: SKIP (blobs DXC vacios)\n", testName);
        return 0;
    }
    Check(mh::dxil::DxbcRequiresBarycentrics(psUnusedBlob), "v0109: PS unused declara SV_Barycentrics");
    Check(mh::dxil::DxbcRequiresBarycentrics(psUsedBlob), "v0109: PS used declara SV_Barycentrics");
    (void)psUsedBlob;

    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 12 >= MAX_PATH) {
        std::printf("%s: SKIP (SystemDirectory)\n", testName);
        return 0;
    }
    std::wstring d3dPath(sys);
    d3dPath += L"\\d3d12.dll";
    HMODULE mod = LoadLibraryExW(d3dPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryW(d3dPath.c_str());
    if (!mod) {
        std::printf("%s: SKIP (System32\\d3d12.dll no cargable)\n", testName);
        return 0;
    }
    using FnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using FnGetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    auto createDevice = reinterpret_cast<FnCreateDevice>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateDevice")));
    auto getDebugInterface = reinterpret_cast<FnGetDebugInterface>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12GetDebugInterface")));
    auto serializeVrs = reinterpret_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12SerializeVersionedRootSignature")));
    auto createDeser = reinterpret_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateVersionedRootSignatureDeserializer")));
    if (!createDevice || !getDebugInterface || !serializeVrs || !createDeser) {
        FreeLibrary(mod);
        std::printf("%s: SKIP (exports D3D12 incompletos)\n", testName);
        return 0;
    }

    ID3D12Debug* debug = nullptr;
    HRESULT hr = getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(&debug));
    if (FAILED(hr) || !debug) {
        FreeLibrary(mod);
        std::printf("%s: SKIP (Debug Layer no disponible hr=0x%08x)\n", testName, static_cast<unsigned>(hr));
        return 0;
    }
    debug->EnableDebugLayer();
    debug->Release();

    wchar_t tempBase[MAX_PATH] = {};
    const DWORD tn = GetTempPathW(MAX_PATH, tempBase);
    if (!tn || tn + 56 >= MAX_PATH) {
        FreeLibrary(mod);
        std::printf("%s: SKIP (GetTempPathW)\n", testName);
        return 0;
    }
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path tempRoot =
        std::filesystem::path(tempBase) /
        (std::wstring(L"mh_gpu_v0109_") + std::to_wstring(GetCurrentProcessId()) + L"_" +
         std::to_wstring(static_cast<unsigned long long>(stamp)));
    std::filesystem::remove_all(tempRoot, ec);
    const std::filesystem::path logDirPath = tempRoot / L"logs";
    const std::filesystem::path cacheRootPath = tempRoot / L"cache" / L"translated";
    std::filesystem::create_directories(cacheRootPath, ec);
    std::filesystem::create_directories(logDirPath, ec);
    if (ec) {
        FreeLibrary(mod);
        std::printf("%s: SKIP (temp dir)\n", testName);
        return 0;
    }
    const std::wstring logDir = logDirPath.wstring();
    const std::wstring cacheDir = cacheRootPath.wstring();
    SetEnvironmentVariableW(L"MESH_HYBRID_CACHE_DIR", cacheDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_LOG_DIR", logDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_CAPTURE", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_BARRIER_FUSION", L"0");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE", L"off");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE_MB", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_AUTO_FAST", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"0");
    SetEnvironmentVariableW(L"MESH_HYBRID_REGISTRY", nullptr);
    mh::emu::ResetTraceRootsStateForTest();

    mh::emu::SetRootSigApi(serializeVrs, createDeser);
    (void)mh::LogInit(logDir, false, false, std::wstring(), true);
    mh::emu::Init(logDir, logDir, logDir);

    ComPtr<ID3D12Device> dev;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1,
                                        D3D_FEATURE_LEVEL_12_0};
    for (D3D_FEATURE_LEVEL fl : levels) {
        hr = createDevice(nullptr, fl, __uuidof(ID3D12Device), reinterpret_cast<void**>(dev.GetAddressOf()));
        if (SUCCEEDED(hr) && dev) break;
    }
    if (FAILED(hr) || !dev) {
        ClearEnv();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("%s: SKIP (sin dispositivo D3D12 hr=0x%08x)\n", testName, static_cast<unsigned>(hr));
        return 0;
    }

    ComPtr<ID3D12InfoQueue> iq;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(iq.GetAddressOf()))) ||
        !iq) {
        ClearEnv();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("%s: SKIP (ID3D12InfoQueue no disponible)\n", testName);
        return 0;
    }
    ComPtr<ID3D12Device2> dev2;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12Device2), reinterpret_cast<void**>(dev2.GetAddressOf()))) ||
        !dev2) {
        ClearEnv();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("%s: SKIP (sin ID3D12Device2)\n", testName);
        return 0;
    }
    mh::emu::OnDeviceCreated(dev.Get());

    // Soporte real de barycentrics del dispositivo (para el caso PS used).
    unsigned char baryBuf[20] = {};
    const HRESULT hrBary =
        dev->CheckFeatureSupport(static_cast<D3D12_FEATURE>(21), baryBuf, 20u);
    int32_t baryVal = 0;
    std::memcpy(&baryVal, baryBuf + 16, sizeof(baryVal));
    const bool hwBary = SUCCEEDED(hrBary) && baryVal != 0;
    iq->ClearStoredMessages();

    ComPtr<ID3D12CommandQueue> queue;
    {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        qd.NodeMask = 0;
        hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && queue != nullptr, "v0109: CreateCommandQueue");
    }
    if (!queue) {
        ClearEnv();
        mh::emu::OnDeviceDestroyed(dev.Get());
        iq.Reset();
        dev2.Reset();
        dev.Reset();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        return 1;
    }
    ComPtr<ID3D12Fence> fence;
    hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && fence != nullptr, "v0109: CreateFence");

    // --- Root signature sintetica de 63 DW (17 params) ---------------------
    std::vector<D3D12_DESCRIPTOR_RANGE1> dtRanges;
    const std::vector<D3D12_ROOT_PARAMETER1> params63 = Make63DwParams(dtRanges);
    Check(params63.size() == 17u, "v0109: RS 63 DW con 17 parametros");
    std::vector<uint8_t> rawRsBlob;
    uint32_t chosenFlags = 0u;
    for (uint32_t f : {0x0d1eu, 0x011eu}) {
        if (SerializeRs(serializeVrs, params63, f, rawRsBlob)) {
            chosenFlags = f;
            break;
        }
    }
    Check(chosenFlags != 0u && !rawRsBlob.empty(), "v0109: serializa RS 63 DW");
    if (chosenFlags == 0u) {
        ClearEnv();
        FreeLibrary(mod);
        return 1;
    }
    std::vector<uint8_t> canonical;
    if (!mh::emu::CanonicalizeRootSignature(rawRsBlob.data(), rawRsBlob.size(), canonical)) {
        canonical = rawRsBlob;
    }
    mh::emu::RootSigRewrite rw;
    const bool built = mh::emu::BuildRootSignatureVariants(canonical.data(), canonical.size(), rw, false);
    CheckS(built && rw.rewriteGfx && !rw.gfxBlob.empty() && !rw.computeBlob.empty(),
           "v0109: BuildRootSignatureVariants 63 DW");
    if (built) {
        Check(!rw.offIsCbv, "v0109: full mode (gfx 57 DW)");
        Check((rw.gfxCbvShrink == std::vector<std::pair<uint32_t, uint32_t>>{{0u, 20u}}),
              "v0109: gfxCbvShrink == [(0,20)]");
        std::vector<int32_t> expectMap(17);
        for (int32_t i = 0; i < 17; ++i) expectMap[static_cast<size_t>(i)] = i;
        Check(rw.gfxParamMap == expectMap, "v0109: gfx conserva los 17 params");
        const uint32_t expectGfxFlags = (chosenFlags == 0x0d1eu) ? 0xc01u : 0x1u;
        const uint32_t expectComputeFlags = (chosenFlags == 0x0d1eu) ? 0xc00u : 0u;
        Check(rw.gfxFlags == expectGfxFlags, "v0109: gfxFlags");
        Check(rw.computeFlags == expectComputeFlags, "v0109: computeFlags");
    }
    std::vector<uint8_t> hostBlob;
    Check(mh::emu::BuildHostRootSignatureBlob(canonical.data(), canonical.size(), hostBlob),
          "v0109: BuildHostRootSignatureBlob");
    if (!built || hostBlob.empty()) {
        ClearEnv();
        FreeLibrary(mod);
        return 1;
    }
    ComPtr<ID3D12RootSignature> hostRs;
    hr = dev->CreateRootSignature(0, hostBlob.data(), hostBlob.size(), IID_PPV_ARGS(hostRs.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && hostRs != nullptr, "v0109: CreateRootSignature host");
    ComPtr<ID3D12RootSignature> gfxAux;
    hr = dev->CreateRootSignature(0, rw.gfxBlob.data(), rw.gfxBlob.size(),
                                  IID_PPV_ARGS(gfxAux.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && gfxAux != nullptr, "v0109: CreateRootSignature gfx aux (shrunk CBV)");
    ComPtr<ID3D12RootSignature> computeAux;
    hr = dev->CreateRootSignature(0, rw.computeBlob.data(), rw.computeBlob.size(),
                                  IID_PPV_ARGS(computeAux.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && computeAux != nullptr, "v0109: CreateRootSignature compute aux");
    if (!hostRs || !gfxAux || !computeAux) {
        ClearEnv();
        FreeLibrary(mod);
        return 1;
    }
    mh::emu::RegisterRootSignatureExt(hostRs.Get(), 0, canonical.data(), canonical.size(), rw,
                                      gfxAux.Detach(), computeAux.Detach());
    CheckInfoQueue(iq.Get(), "rs_63dw_create");

    // -------------------------------------------------------------------------
    // (a) PS unused SV_Barycentrics con override sin soporte -> sanitizacion
    // -------------------------------------------------------------------------
    mh::emu::SetDeviceBarycentricsOverrideForTest(dev.Get(), 0);
    mh::emu::ResetPsBarycentricsCacheForTest();
    Check(!mh::emu::DeviceBarycentricsSupported(dev.Get()), "v0109: override 0 fuerza sin barycentrics");

    void* meshPsoRaw = nullptr;
    hr = CreateMeshPso(dev2.Get(), hostRs.Get(), msBlob, psUnusedBlob, &meshPsoRaw);
    CheckS(SUCCEEDED(hr) && meshPsoRaw != nullptr,
           "v0109 (a): HandleCreateMeshPipelineState PS unused bary sanitizado");
    Check(mh::emu::IsEmuPso(meshPsoRaw), "v0109 (a): PSO emulado registrado");

    // El PS sanitizado queda cacheado globalmente por hash del PS original.
    {
        auto san = mh::emu::SanitizePsForDevice(dev.Get(), psUnusedBlob);
        Check(san != nullptr, "v0109 (a): PS sanitizado en cache global");
        if (san) {
            Check(!mh::dxil::DxbcRequiresBarycentrics(*san),
                  "v0109 (a): PS sanitizado ya no declara SV_Barycentrics");
            Check(*san != psUnusedBlob, "v0109 (a): bytes sanitizados distintos del original");
        }
    }
    mh::LogFlushBestEffort();
    {
        const std::string cap = ReadAllFile(logDir + L"\\capture.jsonl");
        Check(cap.find("PS barycentrics sanitized") != std::string::npos,
              "v0109 (a): captura registra PS barycentrics sanitized");
        Check(cap.find("driver_pso_failure") == std::string::npos,
              "v0109 (a): sin driver_pso_failure al crear PSOs");
    }

    if (meshPsoRaw) {
        const mh::emu::EmuClOps cops = ClOps();
        ComPtr<ID3D12Resource> dataBuf = CreateBufferResource(
            dev.Get(), 1024, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, "data_buf");
        ComPtr<ID3D12Resource> ibBuf = CreateBufferResource(
            dev.Get(), 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, "ib_buf");
        ComPtr<ID3D12Resource> rtRes = CreateTexture2dRt(dev.Get());
        ComPtr<ID3D12Resource> rbRes = CreateBufferResource(
            dev.Get(), kReadbackBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
            "rb_res");
        ComPtr<ID3D12DescriptorHeap> rtvHeap;
        if (rtRes) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = 1;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            hd.NodeMask = 0;
            hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(rtvHeap.GetAddressOf()));
            CheckS(SUCCEEDED(hr) && rtvHeap != nullptr, "v0109 (a): CreateDescriptorHeap RTV");
        }
        // La RS 63 DW conserva los flags heap-direct (0xc00): el Debug Layer exige
        // heaps shader-visible enlazados antes de Set*RootSignature.
        ComPtr<ID3D12DescriptorHeap> srvHeap;
        ComPtr<ID3D12DescriptorHeap> sampHeap;
        {
            D3D12_DESCRIPTOR_HEAP_DESC srvHd{};
            srvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            srvHd.NumDescriptors = 4;
            srvHd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            srvHd.NodeMask = 0;
            hr = dev->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(srvHeap.GetAddressOf()));
            CheckS(SUCCEEDED(hr) && srvHeap != nullptr, "v0109 (a): CreateDescriptorHeap SRV");
            D3D12_DESCRIPTOR_HEAP_DESC sampHd{};
            sampHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            sampHd.NumDescriptors = 1;
            sampHd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            sampHd.NodeMask = 0;
            hr = dev->CreateDescriptorHeap(&sampHd, IID_PPV_ARGS(sampHeap.GetAddressOf()));
            CheckS(SUCCEEDED(hr) && sampHeap != nullptr, "v0109 (a): CreateDescriptorHeap Sampler");
        }
        ComPtr<ID3D12CommandAllocator> alloc;
        hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && alloc != nullptr, "v0109 (a): CreateCommandAllocator");
        ComPtr<ID3D12GraphicsCommandList6> cl6;
        if (alloc) {
            hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                        __uuidof(ID3D12GraphicsCommandList6),
                                        reinterpret_cast<void**>(cl6.GetAddressOf()));
        }
        CheckS(SUCCEEDED(hr) && cl6 != nullptr, "v0109 (a): CreateCommandList6");
        if (dataBuf && ibBuf && rtRes && rbRes && rtvHeap && srvHeap && sampHeap && alloc && cl6 && fence) {
            D3D12_RANGE zeroRange{0, 0};
            void* mapped = nullptr;
            hr = dataBuf->Map(0, &zeroRange, &mapped);
            if (SUCCEEDED(hr) && mapped) {
                std::memset(mapped, 0, 1024);
                dataBuf->Unmap(0, nullptr);
            }
            const uint64_t ibVa = static_cast<uint64_t>(ibBuf->GetGPUVirtualAddress());
            const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            dev->CreateRenderTargetView(rtRes.Get(), nullptr, rtvCpu);

            ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
            mh::emu::OnClReset(cl);
            mh::track::OnCmdReset(cl, nullptr);
            {
                ID3D12DescriptorHeap* heaps[2] = {srvHeap.Get(), sampHeap.Get()};
                cl->SetDescriptorHeaps(2, heaps);
            }

            mh::emu::PrepareNewGraphicsRootSignature(cl, cops);
            mh::track::OnCmdSetRootSignature(cl, true, hostRs.Get());
            cl->SetGraphicsRootSignature(hostRs.Get());
            UINT b0vs[20] = {};
            b0vs[0] = 200u;
            BindGfxConsts(cl, 0, b0vs, 20);
            UINT b0ps[20] = {};
            b0ps[5] = 100u;
            b0ps[10] = 50u;
            BindGfxConsts(cl, 8, b0ps, 20);
            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = ibVa;
            ibv.SizeInBytes = 12;
            ibv.Format = DXGI_FORMAT_R16_UINT;
            cl->IASetIndexBuffer(&ibv);
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            mh::track::OnCmdIndexBuffer(cl, &ibv);
            mh::track::OnCmdTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            mh::track::OnCmdSetPso(cl, meshPsoRaw);
            cl->SetPipelineState(static_cast<ID3D12PipelineState*>(meshPsoRaw));
            cl->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
            {
                const FLOAT color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                cl->ClearRenderTargetView(rtvCpu, color, 0, nullptr);
            }
            {
                D3D12_VIEWPORT vp{};
                vp.TopLeftX = 0.0f;
                vp.TopLeftY = 0.0f;
                vp.Width = static_cast<float>(kRtSize);
                vp.Height = static_cast<float>(kRtSize);
                vp.MinDepth = 0.0f;
                vp.MaxDepth = 1.0f;
                cl->RSSetViewports(1, &vp);
                D3D12_RECT rect{0, 0, static_cast<LONG>(kRtSize), static_cast<LONG>(kRtSize)};
                cl->RSSetScissorRects(1, &rect);
            }
            const bool drawn = mh::emu::HandleDispatchMesh(cl6.Get(), 1, 1, 1, cops);
            CheckS(drawn, "v0109 (a): DispatchMesh emulado con RS 63 DW shrink");
            mh::emu::FlushEmuStateIfActive(cl, cops);

            // Copia RT -> readback.
            {
                D3D12_RESOURCE_BARRIER bar{};
                bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                bar.Transition.pResource = rtRes.Get();
                bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                bar.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                cl->ResourceBarrier(1, &bar);
                D3D12_TEXTURE_COPY_LOCATION dst{};
                dst.pResource = rbRes.Get();
                dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint.Offset = 0;
                dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                dst.PlacedFootprint.Footprint.Width = kRtSize;
                dst.PlacedFootprint.Footprint.Height = kRtSize;
                dst.PlacedFootprint.Footprint.Depth = 1;
                dst.PlacedFootprint.Footprint.RowPitch = kReadbackRowPitch;
                D3D12_TEXTURE_COPY_LOCATION src{};
                src.pResource = rtRes.Get();
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src.SubresourceIndex = 0;
                cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            }
            const HRESULT closeHr = cl->Close();
            if (closeHr != S_OK) {
                CheckInfoQueue(iq.Get(), "scenario_a_close_failed");
                CheckS(false, "v0109 (a): CL Close() debe ser S_OK");
            } else {
                ID3D12CommandList* lists[1] = {static_cast<ID3D12CommandList*>(cl)};
                void** qvt = *reinterpret_cast<void***>(queue.Get());
                auto origExec = reinterpret_cast<mh::emu::PFN_QueueExecuteCommandLists>(qvt[10]);
                mh::emu::HandleExecuteCommandLists(queue.Get(), 1, lists, origExec);
                const HRESULT signalHr = queue->Signal(fence.Get(), 1);
                CheckS(SUCCEEDED(signalHr), "v0109 (a): Queue::Signal");
                CheckS(WaitFence(fence.Get(), 1), "v0109 (a): fence completa");
                const HRESULT removedReason = dev->GetDeviceRemovedReason();
                char rrWhat[160];
                std::snprintf(rrWhat, sizeof rrWhat, "v0109 (a): device no removido (hr=0x%08x)",
                              static_cast<unsigned>(removedReason));
                CheckS(SUCCEEDED(removedReason), rrWhat);
                void* rbMapped = nullptr;
                D3D12_RANGE rbRange{0, static_cast<SIZE_T>(kReadbackBytes)};
                hr = rbRes->Map(0, &rbRange, &rbMapped);
                CheckS(SUCCEEDED(hr) && rbMapped != nullptr, "v0109 (a): Map readback");
                if (SUCCEEDED(hr) && rbMapped) {
                    uint32_t pixel = 0;
                    std::memcpy(&pixel, rbMapped, sizeof(pixel));
                    rbRes->Unmap(0, nullptr);
                    const unsigned r = pixel & 0xffu;
                    const unsigned g = (pixel >> 8) & 0xffu;
                    const unsigned b = (pixel >> 16) & 0xffu;
                    char pxWhat[200];
                    std::snprintf(pxWhat, sizeof pxWhat,
                                  "v0109 (a): pixel (r,g,b)~=(200,100,50) got=(%u,%u,%u) raw=0x%08x",
                                  r, g, b, pixel);
                    CheckS(r >= 199u && r <= 201u && g >= 99u && g <= 101u && b >= 49u && b <= 51u,
                           pxWhat);
                }
            }
            CheckInfoQueue(iq.Get(), "scenario_a_bary_unused");
            mh::LogFlushBestEffort();
            {
                const std::string cap = ReadAllFile(logDir + L"\\capture.jsonl");
                if (mh::emu::Tier0EnabledForTest()) {
                    Check(cap.find("DispatchMesh emulado variant=TIER0") != std::string::npos,
                          "v0109 (a): DispatchMesh emulado ruta TIER0 (force)");
                } else {
                    Check(cap.find("DispatchMesh emulado variant=FAST") != std::string::npos,
                          "v0109 (a): DispatchMesh emulado ruta FAST");
                }
                Check(cap.find("driver_pso_failure") == std::string::npos,
                      "v0109 (a): sin driver_pso_failure tras DispatchMesh");
            }
            mh::emu::OnClDestroyed(cl);
        }
    }

    // -------------------------------------------------------------------------
    // (b) PS used SV_Barycentrics: no se sanitiza (warn-once); creacion del PSO
    //     dependiente del dispositivo (solo se exige con soporte real).
    // -------------------------------------------------------------------------
    {
        mh::emu::SetDeviceBarycentricsOverrideForTest(dev.Get(), 0);
        mh::emu::ResetPsBarycentricsCacheForTest();
        Check(mh::emu::SanitizePsForDevice(dev.Get(), psUsedBlob) == nullptr,
              "v0109 (b): PS used no se sanitiza (dev sin soporte)");
        Check(mh::emu::SanitizePsForDevice(dev.Get(), psUsedBlob) == nullptr,
              "v0109 (b): PS used reintenta (sin cache negativa)");
        mh::LogFlushBestEffort();
        const std::string cap = ReadAllFile(logDir + L"\\capture.jsonl");
        Check(CountSubstr(cap, "PS usa SV_Barycentrics") == 1u,
              "v0109 (b): warning PS used una sola vez (warn-once)");
        Check(cap.find("PS barycentrics sanitize fallo") == std::string::npos,
              "v0109 (b): PS used no es fallo de sanitizacion");
        CheckInfoQueue(iq.Get(), "scenario_b_sanitize_used");
    }
    // Restaurar soporte real del dispositivo para el caso dependiente.
    mh::emu::SetDeviceBarycentricsOverrideForTest(dev.Get(), -1);
    const bool devBary = mh::emu::DeviceBarycentricsSupported(dev.Get());
    Check(devBary == hwBary, "v0109 (b): DeviceBarycentricsSupported coincide con el driver");
    if (hwBary) {
        mh::emu::ResetPsBarycentricsCacheForTest();
        void* usedPsoRaw = nullptr;
        const HRESULT hrUsed = CreateMeshPso(dev2.Get(), hostRs.Get(), msBlob, psUsedBlob, &usedPsoRaw);
        CheckS(SUCCEEDED(hrUsed) && usedPsoRaw != nullptr,
               "v0109 (b): PS used PSO S_OK con device que soporta barycentrics");
        mh::LogFlushBestEffort();
        const std::string cap = ReadAllFile(logDir + L"\\capture.jsonl");
        Check(cap.find("PS barycentrics sanitized") != std::string::npos,
              "v0109 (b): solo la PS unused genero linea de sanitizacion");
        Check(cap.find("driver_pso_failure") == std::string::npos,
              "v0109 (b): sin driver_pso_failure con PS used");
        CheckInfoQueue(iq.Get(), "scenario_b_bary_used_pso");
    } else {
        std::printf("%s: INFO PS used SV_Barycentrics: device sin soporte, creacion PSO omitida (device dependent)\n",
                    testName);
    }

    ClearEnv();
    mh::emu::OnDeviceDestroyed(dev.Get());
    mh::emu::ResetPsBarycentricsCacheForTest();
    queue.Reset();
    fence.Reset();
    hostRs.Reset();
    iq.Reset();
    dev2.Reset();
    dev.Reset();
    FreeLibrary(mod);
    std::filesystem::remove_all(tempRoot, ec);

    if (g_failures == 0) {
        std::printf("%s: OK (infoqueue_errors=0 warnings=0 flags=0x%x hw_bary=%d)\n", testName, chosenFlags,
                    hwBary ? 1 : 0);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, g_failures);
    return 1;
#endif
}

}  // namespace

int test_v0109_gpu_barycentrics_root_sig_main() { return RunGpuTest(); }
