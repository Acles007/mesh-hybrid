// Test GPU real con Debug Layer (v0.10.15): z-prepass (PS null) + color pass
// DEPTH_FUNC_EQUAL, y paridad FAST/FALLBACK con nointerpolation, alpha cutout,
// SV_IsFrontFace y SV_PrimitiveID. Sin rutas locales.
#include "test_v0101x_gpu_common.h"

#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC)
int test_v01015_gpu_zprepass_attr_parity_main() {
    std::printf("gpu_v01015_zprepass_attr_parity_debug_layer: SKIP (built sin DXIL/DXC)\n");
    return 0;
}
#else
namespace {

using namespace mh::v01015gpu;

// Full-quad MS estatico con color p0.z/w (horario en NDC).
const char* kMsFastZ = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[128])
{
    SetMeshOutputCounts(4, 2);
    if (gtid < 4u) {
        uint i = gtid & 3u;
        float x = ((i & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((i & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.5, 1.0);
        v.nrm = float3((p0.z & 255u) / 255.0, (p0.w & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 2u) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

// Misma geometria que kMsFastZ mas wave op viva -> bloqueado de FAST (FALLBACK).
const char* kMsWaveZ = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[128])
{
    uint lane = WaveReadLaneFirst(gtid);
    SetMeshOutputCounts(4, 2);
    if (gtid < 4u) {
        uint i = gtid & 3u;
        float x = ((i & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((i & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.5, 1.0);
        v.nrm = float3((p0.z & 255u) / 255.0, (p0.w & 255u) / 255.0, lane / 255.0);
        verts[gtid] = v;
    }
    if (gtid < 2u) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

// Dos triangulos full-screen: prim 0 opaco (col.a=1), prim 1 alpha cutout
// (col.a=0). Salida con atributos nointerpolation.
const char* kMsNointerpCutout = R"HLSL(
struct VSOut { float4 pos : SV_Position; nointerpolation float4 col : COLOR0; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[2])
{
    SetMeshOutputCounts(6, 2);
    if (gtid < 6u) {
        uint k = gtid % 3u;
        float x = (k == 2u) ? 3.0 : -1.0;
        float y = (k == 1u) ? 3.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.5, 1.0);
        if (gtid < 3u) {
            v.col = float4(180.0 / 255.0, 70.0 / 255.0, 0.0, 1.0);
        } else {
            v.col = float4(250.0 / 255.0, 10.0 / 255.0, 0.0, 0.0);
        }
        verts[gtid] = v;
    }
    if (gtid == 0u) { tris[0] = uint3(0, 1, 2); }
    if (gtid == 1u) { tris[1] = uint3(3, 4, 5); }
}
)HLSL";

const char* kPsNointerpCutout = R"HLSL(
struct PSIn { float4 pos : SV_Position; nointerpolation float4 col : COLOR0; };
float4 main(PSIn i, uint primId : SV_PrimitiveID, bool front : SV_IsFrontFace) : SV_Target {
    clip(i.col.a - 0.5);
    float r = i.col.r + float(primId) * (5.0 / 255.0);
    float g = front ? i.col.g : (200.0 / 255.0);
    return float4(r, g, 77.0 / 255.0, 1.0);
}
)HLSL";

void SetViewportScissor(ID3D12GraphicsCommandList* cl) {
    D3D12_VIEWPORT vp{};
    vp.Width = static_cast<float>(kRtSize);
    vp.Height = static_cast<float>(kRtSize);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    cl->RSSetViewports(1, &vp);
    D3D12_RECT rect{0, 0, static_cast<LONG>(kRtSize), static_cast<LONG>(kRtSize)};
    cl->RSSetScissorRects(1, &rect);
}

struct DispatchOpts {
    const D3D12_CPU_DESCRIPTOR_HANDLE* dsv = nullptr;
    bool clearColor = false;
    bool clearDepth = false;
    FLOAT clearDepthValue = 1.0f;
    UINT consts[4] = {0, 0, 0, 0};
};

void DispatchAndCopy(GpuEnv& env, ID3D12RootSignature* hostRs, void* pso, ID3D12Resource* rt,
                     ID3D12Resource* rb, uint64_t rbOffset, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                     const DispatchOpts& opt, const char* label) {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList6> cl6;
    ComPtr<ID3D12Fence> fence;
    if (!CreateCmdObjects(env, alloc, cl6, fence, label)) return;
    ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
    const mh::emu::EmuClOps cops = ClOps();
    SetupGraphics(env, gcl, hostRs, pso, nullptr, label);
    SetRenderTargets(gcl, rtv, opt.dsv);
    if (opt.clearColor) {
        const FLOAT clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        gcl->ClearRenderTargetView(rtv, clear, 0, nullptr);
    }
    if (opt.dsv && opt.clearDepth) {
        gcl->ClearDepthStencilView(*opt.dsv, D3D12_CLEAR_FLAG_DEPTH, opt.clearDepthValue, 0, 0,
                                   nullptr);
    }
    SetViewportScissor(gcl);
    SetGfxConsts(gcl, opt.consts);

    const char* reason = nullptr;
    const bool emulated =
        mh::emu::HandleDispatchMeshReason(cl6.Get(), 1, 1, 1, cops, &reason);
    CheckS(emulated, std::string(label) + ": DispatchMesh emulado");
    CheckS(reason && std::string(reason) == "none", std::string(label) + ": reason==none");
    CheckS(mh::emu::DebugScratchClamped() == 0, std::string(label) + ": scratch_clamped==0");

    mh::emu::FlushEmuStateIfActive(gcl, cops);
    CopyRtToReadbackAt(gcl, rt, rb, rbOffset);
    if (!SubmitAndWait(env, gcl, fence.Get(), 1, label)) {
        DestroyClState(cl6.Get());
        return;
    }
    DestroyClState(cl6.Get());
}

}  // namespace

int test_v01015_gpu_zprepass_attr_parity_main() {
    const char* testName = "gpu_v01015_zprepass_attr_parity_debug_layer";
    g_failures = 0;
    GpuEnv env;
    GpuEnvOptions opt;
    opt.enableDebug = true;
    opt.capture = false;
    opt.packedAttrOff = true;
    if (!SetupEnv(testName, L"zprep", opt, env)) return 0;

    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    mh::emu::SetBarrierFusionOverrideForTest(0);
    mh::emu::DebugResetScratchStats();

    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get(), "zprep rt");
    const uint64_t rbBytes = 10ull * kReadbackBytes;
    ComPtr<ID3D12Resource> rb = CreateBuffer(env.dev.Get(), rbBytes, D3D12_HEAP_TYPE_READBACK,
                                             D3D12_RESOURCE_STATE_COPY_DEST, "zprep rb");
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap = CreateRtvHeap(env.dev.Get(), rt.Get(), rtv, "zprep rtv");
    ComPtr<ID3D12Resource> depth = CreateDepthTex(env.dev.Get(), "zprep depth");
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    ComPtr<ID3D12DescriptorHeap> dsvHeap = CreateDsvHeap(env.dev.Get(), depth.Get(), dsv, "zprep dsv");
    if (!rt || !rb || !rtvHeap || !depth || !dsvHeap) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    // 1) Z-prepass (PS null) + color pass DEPTH_FUNC_EQUAL vs referencias.
    std::vector<uint8_t> psColor;
    std::string derr;
    if (!CompileHlsl(kPsCommonColorFromNrm, L"ps_6_5", psColor, derr)) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            ResetTestOverrides();
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("compile PS color: ") + derr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    const UINT consts[4] = {4, 4, 200, 60};
    int slot = 0;
    const char* msSources[2] = {kMsFastZ, kMsWaveZ};
    const char* msTags[2] = {"fast-z", "wave-fallback-z"};
    for (int t = 0; t < 2; ++t) {
        std::vector<uint8_t> msDxil;
        if (!CompileHlsl(msSources[t], L"ms_6_5", msDxil, derr)) {
            CheckS(false, std::string(msTags[t]) + ": compile MS " + derr);
            ResetTestOverrides();
            TeardownEnv(env);
            return 1;
        }
        D3D12_RASTERIZER_DESC ras = DefaultRasterizer();
        ras.CullMode = D3D12_CULL_MODE_BACK;
        ras.FrontCounterClockwise = FALSE;
        D3D12_DEPTH_STENCIL_DESC dsPre =
            MakeDepthStencil(true, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS_EQUAL);
        D3D12_DEPTH_STENCIL_DESC dsEq =
            MakeDepthStencil(true, D3D12_DEPTH_WRITE_MASK_ZERO, D3D12_COMPARISON_FUNC_EQUAL);
        D3D12_DEPTH_STENCIL_DESC dsRefDis =
            MakeDepthStencil(false, D3D12_DEPTH_WRITE_MASK_ZERO, D3D12_COMPARISON_FUNC_ALWAYS);
        D3D12_DEPTH_STENCIL_DESC dsRefAlw =
            MakeDepthStencil(true, D3D12_DEPTH_WRITE_MASK_ZERO, D3D12_COMPARISON_FUNC_ALWAYS);

        std::string tag(msTags[t]);
        void* psoPre = CreateMeshPsoCustom(env, hostRs.Get(), msDxil, nullptr, ras, dsPre, true,
                                           DXGI_FORMAT_D32_FLOAT, (tag + "/pre").c_str());
        void* psoEq = CreateMeshPsoCustom(env, hostRs.Get(), msDxil, &psColor, ras, dsEq, true,
                                          DXGI_FORMAT_D32_FLOAT, (tag + "/eq").c_str());
        void* psoRefDis = CreateMeshPsoCustom(env, hostRs.Get(), msDxil, &psColor, ras, dsRefDis,
                                              false, DXGI_FORMAT_UNKNOWN, (tag + "/refdis").c_str());
        void* psoRefAlw = CreateMeshPsoCustom(env, hostRs.Get(), msDxil, &psColor, ras, dsRefAlw,
                                              true, DXGI_FORMAT_D32_FLOAT, (tag + "/refalw").c_str());
        if (!psoPre || !psoEq || !psoRefDis || !psoRefAlw) {
            ResetTestOverrides();
            TeardownEnv(env);
            return 1;
        }

        DispatchOpts oPre;
        oPre.dsv = &dsv;
        oPre.clearColor = true;
        oPre.clearDepth = true;
        oPre.clearDepthValue = 1.0f;
        std::memcpy(oPre.consts, consts, sizeof(oPre.consts));
        const int sPre = slot;
        DispatchAndCopy(env, hostRs.Get(), psoPre, rt.Get(), rb.Get(),
                        static_cast<uint64_t>(sPre) * kReadbackBytes, rtv, oPre,
                        (tag + "/prepass").c_str());
        ++slot;

        DispatchOpts oEq;
        oEq.dsv = &dsv;
        oEq.clearColor = false;
        oEq.clearDepth = false;
        std::memcpy(oEq.consts, consts, sizeof(oEq.consts));
        const int sEq = slot;
        DispatchAndCopy(env, hostRs.Get(), psoEq, rt.Get(), rb.Get(),
                        static_cast<uint64_t>(sEq) * kReadbackBytes, rtv, oEq,
                        (tag + "/color-equal").c_str());
        ++slot;

        DispatchOpts oRefDis;
        oRefDis.dsv = nullptr;
        oRefDis.clearColor = true;
        oRefDis.clearDepth = false;
        std::memcpy(oRefDis.consts, consts, sizeof(oRefDis.consts));
        const int sRefDis = slot;
        DispatchAndCopy(env, hostRs.Get(), psoRefDis, rt.Get(), rb.Get(),
                        static_cast<uint64_t>(sRefDis) * kReadbackBytes, rtv, oRefDis,
                        (tag + "/ref-disabled").c_str());
        ++slot;

        DispatchOpts oRefAlw;
        oRefAlw.dsv = &dsv;
        oRefAlw.clearColor = true;
        oRefAlw.clearDepth = true;
        oRefAlw.clearDepthValue = 1.0f;
        std::memcpy(oRefAlw.consts, consts, sizeof(oRefAlw.consts));
        const int sRefAlw = slot;
        DispatchAndCopy(env, hostRs.Get(), psoRefAlw, rt.Get(), rb.Get(),
                        static_cast<uint64_t>(sRefAlw) * kReadbackBytes, rtv, oRefAlw,
                        (tag + "/ref-always").c_str());
        ++slot;

        const uint8_t* mapped = nullptr;
        if (MapReadback(rb.Get(), rbBytes, &mapped, tag.c_str())) {
            CheckAllPixels(mapped, static_cast<uint64_t>(sEq), 200, 60, 77, 1,
                           (tag + "/color-equal").c_str());
            CheckSlotsEqual(mapped, static_cast<uint64_t>(sEq), static_cast<uint64_t>(sRefDis),
                            (tag + "/equal-vs-disabled").c_str());
            CheckSlotsEqual(mapped, static_cast<uint64_t>(sEq), static_cast<uint64_t>(sRefAlw),
                            (tag + "/equal-vs-always").c_str());
            UnmapReadback(rb.Get());
        }
    }

    // 2) Paridad FAST vs FALLBACK: nointerpolation + alpha cutout + SV_PrimitiveID
    //    + SV_IsFrontFace.
    std::vector<uint8_t> msAttr, psAttr;
    if (!CompileHlsl(kMsNointerpCutout, L"ms_6_5", msAttr, derr) ||
        !CompileHlsl(kPsNointerpCutout, L"ps_6_5", psAttr, derr)) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            ResetTestOverrides();
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("compile attr shaders: ") + derr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    mh::emu::SetAutoFastOverrideForTest(1);
    void* psoFast = CreateMeshPso(env, hostRs.Get(), msAttr, psAttr, "attr/fast");
    mh::emu::SetAutoFastOverrideForTest(0);
    void* psoFb = CreateMeshPso(env, hostRs.Get(), msAttr, psAttr, "attr/fallback");
    mh::emu::SetAutoFastOverrideForTest(-1);
    if (!psoFast || !psoFb) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    DispatchOpts oAttr;
    oAttr.clearColor = true;
    const int sFast = slot;
    DispatchAndCopy(env, hostRs.Get(), psoFast, rt.Get(), rb.Get(),
                    static_cast<uint64_t>(sFast) * kReadbackBytes, rtv, oAttr, "attr/fast");
    ++slot;
    const int sFb = slot;
    DispatchAndCopy(env, hostRs.Get(), psoFb, rt.Get(), rb.Get(),
                    static_cast<uint64_t>(sFb) * kReadbackBytes, rtv, oAttr, "attr/fallback");
    ++slot;

    const uint8_t* mapped = nullptr;
    if (MapReadback(rb.Get(), rbBytes, &mapped, "attr")) {
        CheckAllPixels(mapped, static_cast<uint64_t>(sFast), 180, 70, 77, 1, "attr/fast");
        CheckAllPixels(mapped, static_cast<uint64_t>(sFb), 180, 70, 77, 1, "attr/fallback");
        CheckSlotsEqual(mapped, static_cast<uint64_t>(sFast), static_cast<uint64_t>(sFb),
                        "attr/fast-vs-fallback");
        UnmapReadback(rb.Get());
    }
    Check(mh::emu::DebugScratchClamped() == 0, "global scratch_clamped==0");
    Check(mh::emu::DebugScratchAllocFailed() == 0, "global scratch_alloc_failed==0");
    CheckIqClean(env.iq.Get(), "v01015_zprepass_attr");
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    Check(SUCCEEDED(rr), "device_removed_reason==0");

    ResetTestOverrides();
    TeardownEnv(env);
    if (g_failures == 0) {
        std::printf("%s: OK zprepass=exact refs=exact attr_fast_fallback=exact cutout=discarded "
                    "clamped=0 alloc_failed=0 infoqueue=0/0\n",
                    testName);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, g_failures);
    return 1;
}
#endif