#include "test_v0101x_gpu_common.h"

#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC)
int test_v01015_gpu_wave_blocker_main() {
    std::printf("gpu_v01015_wave_blocker_fallback_debug_layer: SKIP (built sin DXIL/DXC)\n");
    return 0;
}
#else
namespace {

using namespace mh::v01015gpu;

const char* kMsWaveBlocked = R"HLSL(
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[8], out indices uint3 tris[1])
{
    uint base = WaveReadLaneFirst(gtid);
    SetMeshOutputCounts(8, 1);
    if (gtid == 5u) { VSOut v; v.pos = float4(-1, -1, 0, 1); v.nrm = float3(base / 255.0, 0, 0); verts[gtid] = v; }
    if (gtid == 6u) { VSOut v; v.pos = float4( 3, -1, 0, 1); v.nrm = float3(base / 255.0, 0, 0); verts[gtid] = v; }
    if (gtid == 7u) { VSOut v; v.pos = float4(-1,  3, 0, 1); v.nrm = float3(base / 255.0, 0, 0); verts[gtid] = v; }
    if (gtid == 0u) { tris[0] = uint3(5, 6, 7); }
}
)HLSL";

const char* kPsColorFromNrm = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; };
float4 main(PSIn i) : SV_Target {
    return float4(i.nrm.r, i.nrm.g, 77.0 / 255.0, 1.0);
}
)HLSL";

}  // namespace

int test_v01015_gpu_wave_blocker_main() {
    const char* testName = "gpu_v01015_wave_blocker_fallback_debug_layer";
    g_failures = 0;
    GpuEnv env;
    GpuEnvOptions opt;
    opt.enableDebug = true;
    opt.capture = false;
    opt.packedAttrOff = true;
    if (!SetupEnv(testName, L"wave", opt, env)) return 0;

    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    mh::emu::SetBarrierFusionOverrideForTest(0);
    mh::emu::DebugResetScratchStats();

    std::vector<uint8_t> msDxil, psDxil;
    std::string derr;
    if (!CompileHlsl(kMsWaveBlocked, L"ms_6_5", msDxil, derr) ||
        !CompileHlsl(kPsColorFromNrm, L"ps_6_5", psDxil, derr)) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            ResetTestOverrides();
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("DXC compile: ") + derr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::string msLl;
    std::string dxcerr;
    Check(mh::dxil::dxc::Disassemble(msDxil, &msLl, &dxcerr) == 0,
          "wave: disassemble MS");
    const auto blocker = mh::dxil::ir::VsModeBlocker(msLl);
    Check(blocker.has_value() &&
              (blocker->find("wave") != std::string::npos ||
               blocker->find("barrier") != std::string::npos),
          "wave: MS bloqueado por wave/barrier");

    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    D3D12_RASTERIZER_DESC ras = DefaultRasterizer();
    ras.FrontCounterClockwise = TRUE;
    void* meshPso = CreateMeshPsoCustom(env, hostRs.Get(), msDxil, &psDxil, ras,
                                        DefaultDepthDisabled(), false, DXGI_FORMAT_UNKNOWN, "wave_pso");
    if (!meshPso) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get(), "wave rt");
    ComPtr<ID3D12Resource> rb = CreateBuffer(env.dev.Get(), kReadbackBytes, D3D12_HEAP_TYPE_READBACK,
                                             D3D12_RESOURCE_STATE_COPY_DEST, "wave rb");
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap = CreateRtvHeap(env.dev.Get(), rt.Get(), rtv, "wave rtv");
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList6> cl6;
    ComPtr<ID3D12Fence> fence;
    if (!rt || !rb || !rtvHeap || !CreateCmdObjects(env, alloc, cl6, fence, "wave")) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
    const mh::emu::EmuClOps cops = ClOps();
    SetupGraphics(env, cl, hostRs.Get(), meshPso, nullptr, "wave");
    ClearRtAndViewport(cl, rtv, nullptr, false, 0.0f);
    const UINT consts[4] = {0, 0, 0, 0};
    SetGfxConsts(cl, consts);

    const char* reason = nullptr;
    const bool emulated = mh::emu::HandleDispatchMeshReason(cl6.Get(), 1, 1, 1, cops, &reason);
    Check(emulated, "wave: DispatchMesh emulado (reason)");
    Check(reason && std::string(reason) == "none", "wave: reason==none");
    Check(mh::emu::DebugScratchClamped() == 0, "wave: scratch_clamped==0");
    Check(mh::emu::DebugScratchAllocFailed() == 0, "wave: scratch_alloc_failed==0");
    mh::emu::FlushEmuStateIfActive(cl, cops);
    CopyRtToReadbackAt(cl, rt.Get(), rb.Get(), 0);
    SubmitAndWait(env, cl, fence.Get(), 1, "wave");

    const uint8_t* mapped = nullptr;
    if (MapReadback(rb.Get(), kReadbackBytes, &mapped, "wave")) {
        CheckAllPixels(mapped, 0, 0, 0, 77, 1, "wave");
        CheckPixelAt(mapped, 0, 0, 0, 0, 0, 77, 1, "wave (0,0)");
        CheckPixelAt(mapped, 0, 7, 7, 0, 0, 77, 1, "wave (7,7)");
        UnmapReadback(rb.Get());
    }
    CheckIqClean(env.iq.Get(), "v01015_wave_blocker");

    DestroyClState(cl6.Get());
    ResetTestOverrides();
    TeardownEnv(env);
    if (g_failures == 0) {
        std::printf("%s: OK pixels=[0,0,77] emulated=1 reason=none clamped=0 infoqueue=0/0\n",
                    testName);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, g_failures);
    return 1;
}
#endif