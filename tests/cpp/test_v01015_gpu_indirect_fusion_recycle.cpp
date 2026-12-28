// Test GPU real con Debug Layer (v0.10.15): ExecuteIndirect(MESH) multi-command
// + prefijo inline de root constants + pCountBuffer GPU-side + reciclado de
// scratch por CLs repetidos, con BARRIER_FUSION ON/OFF y paridad de pixeles.
#include "test_v0101x_gpu_common.h"

#include <array>

#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC)
int test_v01015_gpu_indirect_fusion_recycle_main() {
    std::printf("gpu_v01015_indirect_fusion_recycle_debug_layer: SKIP (built sin DXIL/DXC)\n");
    return 0;
}
#else
namespace {

using namespace mh::v01015gpu;

const char* kMsDynColor = R"HLSL(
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

const char* kMsPrefixCmd = R"HLSL(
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
    bool odd = (p0.w & 1u) != 0u;
    if (gtid < 4 && gtid < verts_n) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? (odd ? 0.5 : -1.0) : (odd ? 1.0 : -0.5);
        float y = ((k & 2u) == 0u) ? (odd ? -0.5 : 1.0) : (odd ? -1.0 : 0.5);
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

const char* kMsWaveFullquad = R"HLSL(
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
        v.nrm = float3(((p0.z + lane) & 255u) / 255.0, (p0.w & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 2u) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

std::vector<uint32_t> RunCase(GpuEnv& env, ID3D12RootSignature* hostRs, void* pso, void* sig,
                              ID3D12Resource* args, uint64_t argsOffset,
                              ID3D12Resource* countBuf, uint64_t countOffset, UINT maxCount,
                              const std::array<UINT, 4>& consts, int clIters, int callsPerCl,
                              const char* label) {
    const mh::emu::EmuClOps cops = ClOps();
    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get(), label);
    ComPtr<ID3D12Resource> rb = CreateBuffer(env.dev.Get(), kReadbackBytes,
                                             D3D12_HEAP_TYPE_READBACK,
                                             D3D12_RESOURCE_STATE_COPY_DEST, label);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap =
        CreateRtvHeap(env.dev.Get(), rt.Get(), rtv, label);
    (void)rtvHeap;
    std::vector<uint32_t> out;
    if (!rt || !rb || !rtvHeap) return out;
    out.reserve(static_cast<size_t>(clIters) * 64u);

    for (int clIter = 0; clIter < clIters; ++clIter) {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList6> cl;
        ComPtr<ID3D12Fence> fence;
        if (!CreateCmdObjects(env, alloc, cl, fence, label)) return out;
        ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl.Get());
        SetupGraphics(env, gcl, hostRs, pso, nullptr, label);
        ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
        SetGfxConsts(gcl, consts.data());

        for (int call = 0; call < callsPerCl; ++call) {
            const uint64_t skipBefore = mh::emu::DebugIndirectSkipCount();
            const bool emulated = mh::emu::HandleExecuteIndirectMesh(
                cl.Get(), sig, maxCount, args, argsOffset, countBuf, countOffset, cops);
            CheckS(emulated, std::string(label) + ": ExecuteIndirect emulado");
            Check(mh::emu::DebugIndirectSkipCount() == skipBefore,
                  "v01015 indirect: skip delta == 0");
        }
        Check(mh::emu::DebugScratchClamped() == 0,
              "v01015 indirect: scratch_clamped == 0 (cl)");

        mh::emu::FlushEmuStateIfActive(gcl, cops);
        CopyRtToReadbackAt(gcl, rt.Get(), rb.Get(), 0);
        if (!SubmitAndWait(env, gcl, fence.Get(), 1, label)) {
            DestroyClState(cl.Get());
            return out;
        }
        const uint8_t* mapped = nullptr;
        if (MapReadback(rb.Get(), kReadbackBytes, &mapped, label)) {
            for (uint32_t y = 0; y < kRtSize; ++y) {
                for (uint32_t x = 0; x < kRtSize; ++x) {
                    const uint64_t off = static_cast<uint64_t>(y) * kReadbackRowPitch +
                                         static_cast<uint64_t>(x) * 4u;
                    uint32_t px = 0;
                    std::memcpy(&px, mapped + off, 4);
                    out.push_back(px);
                }
            }
            UnmapReadback(rb.Get());
        }
        DestroyClState(cl.Get());
    }
    return out;
}

void CheckPixelU32(uint32_t px, const uint32_t exp[3], const char* label) {
    const int got[3] = {static_cast<int>(px & 0xFFu),
                        static_cast<int>((px >> 8) & 0xFFu),
                        static_cast<int>((px >> 16) & 0xFFu)};
    for (int c = 0; c < 3; ++c) {
        if (std::abs(got[c] - static_cast<int>(exp[c])) > 1) {
            char buf[256];
            std::snprintf(buf, sizeof buf,
                          "%s: canal %d got=%d expected=%u px=0x%08x", label, c, got[c], exp[c],
                          px);
            Check(false, buf);
        }
    }
}

void AssertSnapshotAll(const std::vector<uint32_t>& pixels, int snapshots, uint32_t er,
                       uint32_t eg, uint32_t eb, const char* label) {
    Check(pixels.size() == static_cast<size_t>(snapshots) * 64u,
          (std::string(label) + ": snapshot count").c_str());
    const uint32_t exp[3] = {er, eg, eb};
    for (int snap = 0; snap < snapshots; ++snap) {
        for (size_t i = 0; i < 64u && (static_cast<size_t>(snap) * 64u + i) < pixels.size(); ++i) {
            CheckPixelU32(pixels[static_cast<size_t>(snap) * 64u + i], exp, label);
        }
    }
}

void AssertSnapshotPrefix(const std::vector<uint32_t>& pixels, int snapshots, const char* label) {
    Check(pixels.size() == static_cast<size_t>(snapshots) * 64u,
          (std::string(label) + ": snapshot count").c_str());
    const uint32_t tl[3] = {200, 40, 77};
    const uint32_t br[3] = {100, 21, 77};
    for (int snap = 0; snap < snapshots; ++snap) {
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                const size_t idx = static_cast<size_t>(snap) * 64u +
                                   static_cast<size_t>(y) * 8u + static_cast<size_t>(x);
                if (idx >= pixels.size()) continue;
                const bool inTl = x < 2 && y < 2;
                const bool inBr = x >= 6 && y >= 6;
                if (inTl) {
                    CheckPixelU32(pixels[idx], tl, label);
                } else if (inBr) {
                    CheckPixelU32(pixels[idx], br, label);
                } else if (pixels[idx] != 0u) {
                    char buf[200];
                    std::snprintf(buf, sizeof buf,
                                  "%s: pixel espurio (%d,%d) px=0x%08x", label, x, y,
                                  pixels[idx]);
                    Check(false, buf);
                }
            }
        }
    }
}

struct RunOutputs {
    std::vector<uint32_t> fast;
    std::vector<uint32_t> prefix;
    std::vector<uint32_t> wave;
};

}  // namespace

int test_v01015_gpu_indirect_fusion_recycle_main() {
    const char* testName = "gpu_v01015_indirect_fusion_recycle_debug_layer";
    g_failures = 0;
    GpuEnv env;
    GpuEnvOptions opt;
    opt.enableDebug = true;
    opt.capture = false;
    opt.packedAttrOff = true;
    if (!SetupEnv(testName, L"indir", opt, env)) return 0;

    SetEnvA("MESH_HYBRID_FAST_R16_MODE", "compacted");
    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    mh::emu::DebugResetScratchStats();

    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::string derr;
    std::vector<uint8_t> psDxil, msDyn, msPrefix, msWave;
    bool compiled = CompileHlsl(kPsCommonColorFromNrm, L"ps_6_5", psDxil, derr) &&
                    CompileHlsl(kMsDynColor, L"ms_6_5", msDyn, derr) &&
                    CompileHlsl(kMsPrefixCmd, L"ms_6_5", msPrefix, derr) &&
                    CompileHlsl(kMsWaveFullquad, L"ms_6_5", msWave, derr);
    if (!compiled) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            ResetTestOverrides();
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("compile shaders: ") + derr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    void* psoDyn = CreateMeshPso(env, hostRs.Get(), msDyn, psDxil, "pso-dyn");
    void* psoPrefix = CreateMeshPso(env, hostRs.Get(), msPrefix, psDxil, "pso-prefix");
    void* psoWave = CreateMeshPso(env, hostRs.Get(), msWave, psDxil, "pso-wave");
    if (!psoDyn || !psoPrefix || !psoWave) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    ID3D12CommandSignature* sigFast = CreateMeshSignature(env, nullptr, 16, "sig-fast");
    ComPtr<ID3D12Resource> argsFast = CreateUploadU32s(
        env.dev.Get(),
        {2u, 1u, 1u, 0xDEADBEEFu, 2u, 1u, 1u, 0xCAFEBABEu}, "args-fast");
    ComPtr<ID3D12Resource> countFast = CreateUploadU32s(env.dev.Get(), {2u}, "count-fast");

    ID3D12CommandSignature* sigPrefix = CreatePrefixMeshSignature(env, hostRs.Get(), "sig-prefix");
    ComPtr<ID3D12Resource> argsPrefix = CreateUploadU32s(
        env.dev.Get(),
        {2u, 4u, 100u, 21u, 2u, 1u, 1u, 0xDEADBEEFu,
         2u, 4u, 200u, 40u, 2u, 1u, 1u, 0xCAFEBABEu},
        "args-prefix");

    ID3D12CommandSignature* sigWave = CreateMeshSignature(env, nullptr, 12, "sig-wave");
    ComPtr<ID3D12Resource> argsWave =
        CreateUploadU32s(env.dev.Get(), {1u, 1u, 1u, 1u, 1u, 1u}, "args-wave");
    if (!sigFast || !sigPrefix || !sigWave || !argsFast || !countFast || !argsPrefix || !argsWave) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    const std::array<UINT, 4> cFast = {2, 4, 180, 70};
    const std::array<UINT, 4> cPrefix = {0, 0, 1, 1};
    const std::array<UINT, 4> cWave = {4, 4, 180, 70};
    RunOutputs runs[2];
    const bool fusions[2] = {true, false};
    const char* tags[2] = {"fusion-on", "fusion-off"};
    for (int fi = 0; fi < 2; ++fi) {
        const bool fusion = fusions[fi];
        mh::emu::SetBarrierFusionOverrideForTest(fusion ? 1 : 0);
        mh::emu::DebugResetScratchStats();
        const uint64_t skipBefore = mh::emu::DebugIndirectSkipCount();

        runs[fi].fast = RunCase(env, hostRs.Get(), psoDyn, sigFast, argsFast.Get(), 0,
                                countFast.Get(), 0, 2, cFast, 2, 17, tags[fi]);
        AssertSnapshotAll(runs[fi].fast, 2, 180, 70, 77, tags[fi]);

        runs[fi].prefix = RunCase(env, hostRs.Get(), psoPrefix, sigPrefix, argsPrefix.Get(), 0,
                                  nullptr, 0, 2, cPrefix, 2, 4, tags[fi]);
        AssertSnapshotPrefix(runs[fi].prefix, 2, tags[fi]);

        runs[fi].wave = RunCase(env, hostRs.Get(), psoWave, sigWave, argsWave.Get(), 0, nullptr, 0,
                                2, cWave, 1, 4, tags[fi]);
        AssertSnapshotAll(runs[fi].wave, 1, 180, 70, 77, tags[fi]);

        Check(mh::emu::DebugIndirectSkipCount() == skipBefore,
              "v01015 indirect: skip delta == 0 (fase)");
        Check(mh::emu::DebugScratchClamped() == 0,
              "v01015 indirect: scratch_clamped == 0 (fase)");
        Check(mh::emu::DebugScratchAllocFailed() == 0,
              "v01015 indirect: scratch_alloc_failed == 0 (fase)");
    }

    Check(runs[0].fast == runs[1].fast,
          "v01015 indirect: pixeles FAST fusion ON/OFF iguales");
    Check(runs[0].prefix == runs[1].prefix,
          "v01015 indirect: pixeles prefix fusion ON/OFF iguales");
    Check(runs[0].wave == runs[1].wave,
          "v01015 indirect: pixeles wave fallback fusion ON/OFF iguales");

    Check(mh::emu::DebugScratchClamped() == 0, "v01015 indirect: global scratch_clamped == 0");
    Check(mh::emu::DebugScratchAllocFailed() == 0,
          "v01015 indirect: global scratch_alloc_failed == 0");
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    Check(SUCCEEDED(rr), "v01015 indirect: device_removed_reason == 0");
    CheckIqClean(env.iq.Get(), "v01015_indirect_fusion_recycle");

    if (sigFast) sigFast->Release();
    if (sigPrefix) sigPrefix->Release();
    if (sigWave) sigWave->Release();
    ResetTestOverrides();
    TeardownEnv(env);
    if (g_failures == 0) {
        std::printf("%s: OK fusion_on_off=pixel_equal max_count=2 count_buf=1 prefix=1 "
                    "wave_fallback=1 skip=0 clamped=0 alloc_failed=0 infoqueue=0/0\n",
                    testName);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, g_failures);
    return 1;
}
#endif