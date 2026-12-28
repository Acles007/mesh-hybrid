// Test GPU real con Debug Layer (v0.10.14): paridad TOPO=auto vs off en una
// carga estilo jason (28 PSOs / 6 MS unicos, mayoria indirect, enhanced
// barriers, tablas CBV dependientes, Tier-0 static direct y microbench).
#include "test_v0101x_gpu_common.h"

#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC)
int test_v01014_gpu_topo_auto_jason_parity_main() {
    std::printf("gpu_v01014_topo_auto_jason_parity_debug_layer: SKIP (built sin DXIL/DXC)\n");
    return 0;
}
#else
namespace {

using namespace mh::v01015gpu;

const char* kMsTableA = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[4], out indices uint3 tris[2])
{
    SetMeshOutputCounts(4, 2);
    if (gtid < 4) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3((p0.z & 255u) / 255.0, (p0.w & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 2) {
        uint swap = p0.x & 1u;
        uint t = gtid ^ swap;
        tris[gtid] = ((t & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kMsTableB = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[4], out indices uint3 tris[2])
{
    SetMeshOutputCounts(4, 2);
    if (gtid < 4) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3((p0.z & 255u) / 255.0, (p0.w & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 2) {
        uint swap = (p0.x ^ p0.y) & 1u;
        uint t = gtid ^ swap;
        tris[gtid] = ((t & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kMsTableC = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[4], out indices uint3 tris[2])
{
    SetMeshOutputCounts(4, 2);
    if (gtid < 4) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3((p0.z & 255u) / 255.0, (p0.w & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 2) {
        uint swap = (p0.x + p0.y) & 1u;
        uint t = gtid ^ swap;
        tris[gtid] = ((t & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kMsTableD = R"HLSL(
cbuffer Params : register(b0) { uint4 p0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[4], out indices uint3 tris[2])
{
    SetMeshOutputCounts(4, 2);
    if (gtid < 4) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3((p0.z & 255u) / 255.0, (p0.w & 255u) / 255.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 2) {
        uint swap = (p0.x ^ (p0.y >> 1)) & 1u;
        uint t = gtid ^ swap;
        tris[gtid] = ((t & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kMsIndirect = R"HLSL(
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

const char* kMsStaticDirect = R"HLSL(
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[126])
{
    SetMeshOutputCounts(64, 126);
    if (gtid < 64) {
        uint k = gtid & 3u;
        float x = ((k & 1u) == 0u) ? -1.0 : 1.0;
        float y = ((k & 2u) == 0u) ?  1.0 : -1.0;
        VSOut v;
        v.pos = float4(x, y, 0.0, 1.0);
        v.nrm = float3(0.0, 0.0, 1.0);
        verts[gtid] = v;
    }
    if (gtid < 126) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

struct ClRec {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList6> cl;
};

ClRec MakeCl(GpuEnv& env, ID3D12RootSignature* hostRs, void* pso, ID3D12DescriptorHeap* heap,
             const char* label) {
    ClRec rec;
    if (!CreateAllocAndCl(env, rec.alloc, rec.cl, label)) return rec;
    ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(rec.cl.Get());
    SetupGraphics(env, gcl, hostRs, pso, heap, label);
    return rec;
}

void CaptureSlot(ID3D12GraphicsCommandList* gcl, ID3D12Resource* rt, ID3D12Resource* rb,
                 int slot, const mh::emu::EmuClOps& cops) {
    mh::emu::FlushEmuStateIfActive(gcl, cops);
    CopyRtToReadbackAt(gcl, rt, rb, static_cast<uint64_t>(slot) * kReadbackBytes);
}

void SubmitCls(GpuEnv& env, std::vector<ClRec>& cls, uint64_t fenceVal, const char* label) {
    std::vector<ID3D12CommandList*> lists;
    lists.reserve(cls.size());
    for (auto& rec : cls) {
        const HRESULT hr = rec.cl->Close();
        CheckS(SUCCEEDED(hr), std::string(label) + ": CL Close");
        lists.push_back(static_cast<ID3D12CommandList*>(rec.cl.Get()));
    }
    SubmitLists(env.queue.Get(), lists.data(), static_cast<UINT>(lists.size()));
    ComPtr<ID3D12Fence> fence;
    const HRESULT fhr =
        env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(fhr) && fence != nullptr, std::string(label) + ": CreateFence");
    if (fence) SignalAndWait(env, fence.Get(), fenceVal, label);
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    CheckS(SUCCEEDED(rr), std::string(label) + ": device no removido");
    for (auto& rec : cls) {
        DestroyClState(rec.cl.Get());
    }
    cls.clear();
}
std::vector<uint32_t> RunMixedPhase(GpuEnv& env, ID3D12RootSignature* rootSimple,
                                    ID3D12RootSignature* rootTable, const TableBinding& tb,
                                    void* sig, void* psoIndirect, void* psoEnh, void* psoTableA,
                                    void* psoTableB, void* psoTableC, void* psoTableD,
                                    const char* label) {
    const mh::emu::EmuClOps cops = ClOps();
    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get(), label);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap =
        CreateRtvHeap(env.dev.Get(), rt.Get(), rtv, label);
    (void)rtvHeap;
    constexpr int kSlotsMixed = 4 + 2 + 4 + 5 + 5;
    ComPtr<ID3D12Resource> rb = CreateBuffer(
        env.dev.Get(), static_cast<UINT64>(kSlotsMixed) * kReadbackBytes, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, label);
    if (!rt || !rtvHeap || !rb) return {};
    std::vector<ClRec> cls;
    cls.reserve(9);
    int slot = 0;

    // 1) Mayoria indirect: 4 CLs x 3 DISPATCH_MESH = 12 comandos.
    const std::vector<uint32_t> recs(12, 1u);
    ComPtr<ID3D12Resource> args = CreateUploadU32s(env.dev.Get(), recs, "v01014 args");
    if (!args) return {};
    for (int clI = 0; clI < 4; ++clI) {
        ClRec rec = MakeCl(env, rootSimple, psoIndirect, nullptr, label);
        if (!rec.cl) return {};
        ID3D12GraphicsCommandList* gcl =
            static_cast<ID3D12GraphicsCommandList*>(rec.cl.Get());
        ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
        const UINT consts[4] = {2, 4, 150, 60};
        SetGfxConsts(gcl, consts);
        const bool emulated = mh::emu::HandleExecuteIndirectMesh(
            rec.cl.Get(), sig, 3, args.Get(), 0, nullptr, 0, cops);
        CheckS(emulated, std::string(label) + ": indirect CL debe emularse");
        CaptureSlot(gcl, rt.Get(), rb.Get(), slot, cops);
        ++slot;
        cls.push_back(std::move(rec));
    }

    // 2) CLs con enhanced barrier: fail-safe TopologyCache -> FAST dinamico.
    for (int eb = 0; eb < 2; ++eb) {
        ClRec rec = MakeCl(env, rootSimple, psoEnh, nullptr, label);
        if (!rec.cl) return {};
        mh::track::OnClEnhancedBarrier(rec.cl.Get());
        ID3D12GraphicsCommandList* gcl =
            static_cast<ID3D12GraphicsCommandList*>(rec.cl.Get());
        ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
        const UINT consts[4] = {64, 126, 100, 21};
        SetGfxConsts(gcl, consts);
        const char* reason = nullptr;
        const bool drawn =
            mh::emu::HandleDispatchMeshReason(rec.cl.Get(), 1, 1, 1, cops, &reason);
        CheckS(drawn && reason && std::string(reason) == "none",
               std::string(label) + ": enhanced draw " + std::to_string(eb));
        CaptureSlot(gcl, rt.Get(), rb.Get(), slot, cops);
        ++slot;
        cls.push_back(std::move(rec));
    }

    // 3) Table-dependent msA: mismo handle + descriptor mutado cada draw.
    {
        ClRec rec = MakeCl(env, rootTable, psoTableA, tb.heap.Get(), label);
        if (!rec.cl) return {};
        ID3D12GraphicsCommandList* gcl =
            static_cast<ID3D12GraphicsCommandList*>(rec.cl.Get());
        const D3D12_GPU_DESCRIPTOR_HANDLE h = TableHandle(tb, 0);
        for (int i = 0; i < 4; ++i) {
            mh::emu::NotifyDescriptorMutated();
            ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
            SetTableHandle(gcl, h);
            const char* reason = nullptr;
            const bool drawn =
                mh::emu::HandleDispatchMeshReason(rec.cl.Get(), 1, 1, 1, cops, &reason);
            CheckS(drawn && reason && std::string(reason) == "none",
                   std::string(label) + ": tableA draw " + std::to_string(i));
            CaptureSlot(gcl, rt.Get(), rb.Get(), slot, cops);
            ++slot;
        }
        cls.push_back(std::move(rec));
    }

    // 4) Table-dependent msB: handle y recursos cambian cada draw.
    {
        ClRec rec = MakeCl(env, rootTable, psoTableB, tb.heap.Get(), label);
        if (!rec.cl) return {};
        ID3D12GraphicsCommandList* gcl =
            static_cast<ID3D12GraphicsCommandList*>(rec.cl.Get());
        for (int i = 0; i < 5; ++i) {
            if ((i & 1) == 0) {
                mh::emu::NotifyResourceMutated(0);
            } else {
                mh::emu::NotifyResourceMutated(static_cast<uintptr_t>(0x12345678u));
            }
            const D3D12_GPU_DESCRIPTOR_HANDLE h = TableHandle(tb, static_cast<UINT>(i) % 8u);
            SetTableHandle(gcl, h);
            ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
            const char* reason = nullptr;
            const bool drawn =
                mh::emu::HandleDispatchMeshReason(rec.cl.Get(), 1, 1, 1, cops, &reason);
            CheckS(drawn && reason && std::string(reason) == "none",
                   std::string(label) + ": tableB draw " + std::to_string(i));
            CaptureSlot(gcl, rt.Get(), rb.Get(), slot, cops);
            ++slot;
        }
        cls.push_back(std::move(rec));
    }

    // 5) Bypass por CL alternando dos claves PSO (C/D).
    {
        ClRec rec = MakeCl(env, rootTable, psoTableC, tb.heap.Get(), label);
        if (!rec.cl) return {};
        ID3D12GraphicsCommandList* gcl =
            static_cast<ID3D12GraphicsCommandList*>(rec.cl.Get());
        for (int i = 0; i < 5; ++i) {
            if ((i & 1) == 0) {
                mh::emu::NotifyDescriptorMutated();
            } else {
                mh::emu::NotifyResourceMutated(0);
            }
            void* pso = ((i & 1) == 0) ? psoTableC : psoTableD;
            const UINT hIdx = static_cast<UINT>((i & 1) == 0 ? i : (i + 1)) % 8u;
            SetPsoTracked(gcl, pso);
            SetTableHandle(gcl, TableHandle(tb, hIdx));
            ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
            const char* reason = nullptr;
            const bool drawn =
                mh::emu::HandleDispatchMeshReason(rec.cl.Get(), 1, 1, 1, cops, &reason);
            CheckS(drawn && reason && std::string(reason) == "none",
                   std::string(label) + ": table bypass draw " + std::to_string(i));
            CaptureSlot(gcl, rt.Get(), rb.Get(), slot, cops);
            ++slot;
        }
        cls.push_back(std::move(rec));
    }

    Check(slot == kSlotsMixed, "v01014: slots mixtos == 20");
    SubmitCls(env, cls, 1, label);
    args.Reset();

    const uint8_t* mapped = nullptr;
    std::vector<uint32_t> pixels;
    const uint64_t totalBytes = static_cast<uint64_t>(kSlotsMixed) * kReadbackBytes;
    if (MapReadback(rb.Get(), totalBytes, &mapped, label)) {
        for (int s = 0; s < 4; ++s) {
            CheckPixelAt(mapped, static_cast<uint64_t>(s), 0, 0, 150, 60, 77, 1, label);
        }
        for (int s = 4; s < 6; ++s) {
            CheckPixelAt(mapped, static_cast<uint64_t>(s), 4, 4, 0, 0, 77, 1, label);
        }
        for (int s = 6; s < 10; ++s) {
            CheckPixelAt(mapped, static_cast<uint64_t>(s), 4, 4, 100, 21, 77, 1, label);
        }
        for (int s = 10; s < 15; ++s) {
            CheckPixelAt(mapped, static_cast<uint64_t>(s), 4, 4, 100, 21, 77, 1, label);
        }
        for (int s = 15; s < 20; ++s) {
            CheckPixelAt(mapped, static_cast<uint64_t>(s), 4, 4, 100, 21, 77, 1, label);
        }
        pixels.reserve(kSlotsMixed);
        for (int s = 0; s < kSlotsMixed; ++s) {
            const uint64_t off = static_cast<uint64_t>(s) * kReadbackBytes +
                                 4ull * kReadbackRowPitch + 4ull * 4ull;
            uint32_t px = 0;
            std::memcpy(&px, mapped + off, 4);
            pixels.push_back(px);
        }
        UnmapReadback(rb.Get());
    }
    return pixels;
}

struct StaticPhaseResult {
    std::vector<uint32_t> pixels;
    uint64_t hitsDelta = 0;
    uint64_t fenceDelta = 0;
};

StaticPhaseResult RunStaticHitPhase(GpuEnv& env, ID3D12RootSignature* rootSimple, void* psoFirst,
                                    const std::vector<void*>& otherPsos, const char* label) {
    const mh::emu::EmuClOps cops = ClOps();
    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get(), label);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap =
        CreateRtvHeap(env.dev.Get(), rt.Get(), rtv, label);
    (void)rtvHeap;
    constexpr int kStaticHits = 8;
    const int totalSlots = kStaticHits + static_cast<int>(otherPsos.size());
    ComPtr<ID3D12Resource> rb = CreateBuffer(
        env.dev.Get(), static_cast<UINT64>(totalSlots) * kReadbackBytes,
        D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, label);
    StaticPhaseResult out;
    if (!rt || !rtvHeap || !rb) return out;

    ID3D12Device* dev = env.dev.Get();
    const uint64_t hitsBefore = mh::emu::DebugTopoCacheStats(dev).first;
    const uint64_t fenceBefore = mh::emu::DebugTopoFenceQueries(dev);

    std::vector<ClRec> cls;
    cls.push_back(MakeCl(env, rootSimple, psoFirst, nullptr, label));
    if (cls[0].cl == nullptr) return out;
    ID3D12GraphicsCommandList* gcl =
        static_cast<ID3D12GraphicsCommandList*>(cls[0].cl.Get());
    int slot = 0;
    for (int i = 0; i < kStaticHits; ++i) {
        ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
        const UINT consts[4] = {64, 126, 100, 21};
        SetGfxConsts(gcl, consts);
        const char* reason = nullptr;
        const bool drawn =
            mh::emu::HandleDispatchMeshReason(cls[0].cl.Get(), 1, 1, 1, cops, &reason);
        CheckS(drawn && reason && std::string(reason) == "none",
               std::string(label) + ": static hit draw " + std::to_string(i));
        CaptureSlot(gcl, rt.Get(), rb.Get(), slot, cops);
        ++slot;
    }
    const uint64_t hitsAfterFirst = mh::emu::DebugTopoCacheStats(dev).first;
    const uint64_t fenceAfterFirst = mh::emu::DebugTopoFenceQueries(dev);

    for (size_t k = 0; k < otherPsos.size(); ++k) {
        SetPsoTracked(gcl, otherPsos[k]);
        ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
        const char* reason = nullptr;
        const bool drawn =
            mh::emu::HandleDispatchMeshReason(cls[0].cl.Get(), 1, 1, 1, cops, &reason);
        CheckS(drawn && reason && std::string(reason) == "none",
               std::string(label) + ": static shared-PSO draw " + std::to_string(k));
        CaptureSlot(gcl, rt.Get(), rb.Get(), slot, cops);
        ++slot;
    }
    Check(slot == totalSlots, "v01014: static slots completos");
    SubmitCls(env, cls, 1, label);

    const uint8_t* mapped = nullptr;
    const uint64_t totalBytes = static_cast<uint64_t>(totalSlots) * kReadbackBytes;
    if (MapReadback(rb.Get(), totalBytes, &mapped, label)) {
        for (int s = 0; s < totalSlots; ++s) {
            CheckPixelAt(mapped, static_cast<uint64_t>(s), 4, 4, 0, 0, 77, 1, label);
        }
        out.pixels.reserve(static_cast<size_t>(totalSlots));
        for (int s = 0; s < totalSlots; ++s) {
            const uint64_t off = static_cast<uint64_t>(s) * kReadbackBytes +
                                 4ull * kReadbackRowPitch + 4ull * 4ull;
            uint32_t px = 0;
            std::memcpy(&px, mapped + off, 4);
            out.pixels.push_back(px);
        }
        UnmapReadback(rb.Get());
    }
    out.hitsDelta = hitsAfterFirst >= hitsBefore ? hitsAfterFirst - hitsBefore : 0;
    out.fenceDelta = fenceAfterFirst >= fenceBefore ? fenceAfterFirst - fenceBefore : 0;
    return out;
}

double BenchDispatchLoop(GpuEnv& env, ID3D12RootSignature* rootSimple, void* pso, int n,
                         const char* label) {
    const mh::emu::EmuClOps cops = ClOps();
    std::vector<ClRec> cls;
    cls.push_back(MakeCl(env, rootSimple, pso, nullptr, label));
    if (cls[0].cl == nullptr) return 0.0;
    ID3D12GraphicsCommandList* gcl =
        static_cast<ID3D12GraphicsCommandList*>(cls[0].cl.Get());
    const UINT consts[4] = {64, 126, 100, 21};
    SetGfxConsts(gcl, consts);
    {
        const char* reason = nullptr;
        const bool drawn =
            mh::emu::HandleDispatchMeshReason(cls[0].cl.Get(), 1, 1, 1, cops, &reason);
        CheckS(drawn && reason && std::string(reason) == "none",
               std::string(label) + ": warmup reason==none");
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) {
        const char* reason = nullptr;
        const bool drawn =
            mh::emu::HandleDispatchMeshReason(cls[0].cl.Get(), 1, 1, 1, cops, &reason);
        CheckS(drawn && reason && std::string(reason) == "none",
               std::string(label) + ": draw reason==none");
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double us =
        std::chrono::duration<double, std::micro>(t1 - t0).count();
    SubmitCls(env, cls, 1, label);
    return us;
}
}  // namespace

int test_v01014_gpu_topo_auto_jason_parity_main() {
    const char* testName = "gpu_v01014_topo_auto_jason_parity_debug_layer";
    g_failures = 0;
    GpuEnv env;
    GpuEnvOptions opt;
    opt.enableDebug = true;
    opt.capture = false;
    opt.packedAttrOff = true;
    if (!SetupEnv(testName, L"topoauto", opt, env)) return 0;

    mh::emu::SetBarrierFusionOverrideForTest(0);
    mh::emu::SetTopoCacheEnabledOverrideForTest(1);
    mh::emu::ResetTopoDynamicStatsForTest();
    mh::emu::DebugResetScratchStats();
    mh::emu::ResetTopoAnalysisStatsForTest();
    const uint64_t skipBefore = mh::emu::DebugIndirectSkipCount();

    ComPtr<ID3D12RootSignature> rootSimple;
    ComPtr<ID3D12RootSignature> rootTable;
    bool setupOk = CreateSimpleRootSig(env, rootSimple) && CreateTableRootSig(env, rootTable);
    if (!setupOk) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::string derr;
    std::vector<uint8_t> psDxil;
    if (!CompileHlsl(kPsCommonColorFromNrm, L"ps_6_5", psDxil, derr)) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            ResetTestOverrides();
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("compile PS: ") + derr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::vector<uint8_t> msA, msB, msC, msD, msStatic, msIndirect;
    bool compiled = CompileHlsl(kMsTableA, L"ms_6_5", msA, derr) &&
                    CompileHlsl(kMsTableB, L"ms_6_5", msB, derr) &&
                    CompileHlsl(kMsTableC, L"ms_6_5", msC, derr) &&
                    CompileHlsl(kMsTableD, L"ms_6_5", msD, derr) &&
                    CompileHlsl(kMsStaticDirect, L"ms_6_5", msStatic, derr) &&
                    CompileHlsl(kMsIndirect, L"ms_6_5", msIndirect, derr);
    if (!compiled) {
        if (LooksLikeDxcUnavailable(derr)) {
            std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, derr.c_str());
            ResetTestOverrides();
            TeardownEnv(env);
            return 0;
        }
        CheckS(false, std::string("compile MS: ") + derr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::vector<void*> indirectPsos;
    std::vector<void*> tableAPsos, tableBPsos, tableCPsos, tableDPsos;
    std::vector<void*> staticPsos;
    SetEnvA("MESH_HYBRID_FAST_R16_MODE", "compacted");
    for (int i = 0; i < 4; ++i) {
        void* p = CreateMeshPso(env, rootSimple.Get(), msIndirect, psDxil, "indirect");
        if (!p) {
            ResetTestOverrides();
            TeardownEnv(env);
            return 1;
        }
        indirectPsos.push_back(p);
    }
    SetEnvA("MESH_HYBRID_FAST_R16_MODE", "direct");
    auto create4 = [&](ID3D12RootSignature* rs, const std::vector<uint8_t>& ms,
                       std::vector<void*>& out, const char* label) -> bool {
        for (int i = 0; i < 4; ++i) {
            void* p = CreateMeshPso(env, rs, ms, psDxil, label);
            if (!p) return false;
            out.push_back(p);
        }
        return true;
    };
    bool psoOk = create4(rootTable.Get(), msA, tableAPsos, "tableA") &&
                 create4(rootTable.Get(), msB, tableBPsos, "tableB") &&
                 create4(rootTable.Get(), msC, tableCPsos, "tableC") &&
                 create4(rootTable.Get(), msD, tableDPsos, "tableD");
    if (psoOk) {
        for (int i = 0; i < 8; ++i) {
            void* p = CreateMeshPso(env, rootSimple.Get(), msStatic, psDxil, "static");
            if (!p) {
                psoOk = false;
                break;
            }
            staticPsos.push_back(p);
        }
    }
    if (!psoOk) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    const int totalPsos = static_cast<int>(tableAPsos.size() + tableBPsos.size() +
                                           tableCPsos.size() + tableDPsos.size() +
                                           staticPsos.size() + indirectPsos.size());
    Check(totalPsos == 28, "v01014: total PSOs == 28");

    TableBinding tb = CreateTableBinding(env, 8, "v01014 tb");
    ID3D12CommandSignature* sig = CreateMeshSignature(env, nullptr, 12, "v01014 sig");
    if (!tb.heap || !tb.upload || !sig) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    void* psoIndirect = indirectPsos[0];
    void* psoEnh = staticPsos[1];

    ID3D12Device* dev = env.dev.Get();
    const auto cache0 = mh::emu::DebugTopoCacheStats(dev);
    const auto plan0 = mh::emu::DebugTopoPlanStats(dev);
    const uint64_t analysis0 = mh::emu::DebugTopoAnalysisCalls();
    const uint64_t queue0 = mh::emu::DebugTopoInvQueuePushes();
    const uint64_t dyn0 = mh::emu::DebugTopoDynamicSkips();
    const uint64_t cl0 = mh::emu::DebugTopoClBypassSkips();

    // (A) Carga mixta auto con entradas directas solo de tabla.
    std::vector<uint32_t> autoMixed = RunMixedPhase(
        env, rootSimple.Get(), rootTable.Get(), tb, sig, psoIndirect, psoEnh, tableAPsos[0],
        tableBPsos[0], tableCPsos[0], tableDPsos[0], "auto-mixed");
    const auto cache1 = mh::emu::DebugTopoCacheStats(dev);
    const auto plan1 = mh::emu::DebugTopoPlanStats(dev);
    const uint64_t analysis1 = mh::emu::DebugTopoAnalysisCalls();
    const uint64_t queue1 = mh::emu::DebugTopoInvQueuePushes();
    const uint64_t dyn1 = mh::emu::DebugTopoDynamicSkips();
    const uint64_t cl1 = mh::emu::DebugTopoClBypassSkips();

    Check(cache1.first == cache0.first, "v01014: mixed no debe tener hits TopologyCache");
    const uint64_t mixedMisses = cache1.second >= cache0.second ? cache1.second - cache0.second : 0;
    Check(mixedMisses == 10, "v01014: mixed misses delta == 10");
    const uint64_t planDelta = plan1.first >= plan0.first ? plan1.first - plan0.first : 0;
    Check(planDelta == 10, "v01014: plan_topo_miss delta == 10");
    const uint64_t mixedAnalysis = analysis1 >= analysis0 ? analysis1 - analysis0 : 0;
    Check(mixedAnalysis <= 4, "v01014: analysis calls <= 4 (cache por ms_hash)");
    Check(mixedAnalysis <= mh::emu::TOPO_LOW_HIT_ANALYSIS_BUDGET,
          "v01014: analysis calls dentro del low-hit budget");
    Check(mixedAnalysis < static_cast<uint64_t>(totalPsos),
          "v01014: analysis calls << total_psos");
    Check(queue1 == queue0, "v01014: table-only load sin invalidation queue pushes");
    Check(mh::emu::DebugTopoActiveDirectEntries() == 0,
          "v01014: ACTIVE_TOPO_DIRECT_ENTRIES == 0");
    const uint64_t dynDelta = dyn1 >= dyn0 ? dyn1 - dyn0 : 0;
    Check(dynDelta > 0, "v01014: dyn_skips delta > 0");
    const uint64_t clDelta = cl1 >= cl0 ? cl1 - cl0 : 0;
    Check(clDelta > 0, "v01014: cl_bypass_skips delta > 0");
    Check(mh::emu::DebugIndirectSkipCount() == skipBefore,
          "v01014: indirect ExecuteIndirect nunca debe saltar");
    Check(mh::emu::DebugScratchClamped() == 0, "v01014: scratch_clamped == 0");

    // (B) Fase off: pixeles identicos y cero actividad TopologyCache.
    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    const auto cache2 = mh::emu::DebugTopoCacheStats(dev);
    const auto plan2 = mh::emu::DebugTopoPlanStats(dev);
    const uint64_t analysis2 = mh::emu::DebugTopoAnalysisCalls();
    const uint64_t queue2 = mh::emu::DebugTopoInvQueuePushes();
    const uint64_t dyn2 = mh::emu::DebugTopoDynamicSkips();
    const uint64_t cl2 = mh::emu::DebugTopoClBypassSkips();
    std::vector<uint32_t> offMixed = RunMixedPhase(
        env, rootSimple.Get(), rootTable.Get(), tb, sig, psoIndirect, psoEnh, tableAPsos[0],
        tableBPsos[0], tableCPsos[0], tableDPsos[0], "off-mixed");
    const auto cache3 = mh::emu::DebugTopoCacheStats(dev);
    const auto plan3 = mh::emu::DebugTopoPlanStats(dev);
    const uint64_t misses3 = cache3.second;
    Check(autoMixed == offMixed, "v01014: pixeles auto vs off identicos (mixed)");
    Check(cache3.first == cache2.first && cache3.second == cache2.second &&
              plan3.first == plan2.first && mh::emu::DebugTopoAnalysisCalls() == analysis2 &&
              mh::emu::DebugTopoInvQueuePushes() == queue2 &&
              mh::emu::DebugTopoDynamicSkips() == dyn2 &&
              mh::emu::DebugTopoClBypassSkips() == cl2,
          "v01014: TOPO=off no toca contadores TopologyCache/analysis/detector");
    Check(mh::emu::DebugIndirectSkipCount() == skipBefore, "v01014: indirect skip delta 0 (off)");
    Check(mh::emu::DebugScratchClamped() == 0, "v01014: scratch_clamped 0 (off)");

    // (C) static direct Tier-0 Indexed hits + reuso del cache de analisis.
    mh::emu::SetTopoCacheEnabledOverrideForTest(1);
    const uint64_t hits4 = mh::emu::DebugTopoCacheStats(dev).first;
    const uint64_t analysis3 = mh::emu::DebugTopoAnalysisCalls();
    {
        const mh::emu::EmuClOps cops = ClOps();
        ComPtr<ID3D12Resource> rtW = CreateTexRt(dev, "warmup-static");
        D3D12_CPU_DESCRIPTOR_HANDLE rtvW{};
        ComPtr<ID3D12DescriptorHeap> rtvHeapW =
            CreateRtvHeap(dev, rtW.Get(), rtvW, "warmup-static");
        (void)rtvHeapW;
        std::vector<ClRec> warmList;
        warmList.push_back(MakeCl(env, rootSimple.Get(), staticPsos[0], nullptr, "warmup-static"));
        if (warmList[0].cl == nullptr) {
            ResetTestOverrides();
            TeardownEnv(env);
            return 1;
        }
        ID3D12GraphicsCommandList* gcl =
            static_cast<ID3D12GraphicsCommandList*>(warmList[0].cl.Get());
        ClearRtAndViewport(gcl, rtvW, nullptr, false, 0.0f);
        const UINT consts[4] = {64, 126, 100, 21};
        SetGfxConsts(gcl, consts);
        const char* reason = nullptr;
        const bool drawn =
            mh::emu::HandleDispatchMeshReason(warmList[0].cl.Get(), 1, 1, 1, cops, &reason);
        Check(drawn && reason && std::string(reason) == "none", "v01014: warmup static");
        SubmitCls(env, warmList, 1, "warmup-static");
    }
    Check(mh::emu::DebugTopoCacheStats(dev).second > misses3, "v01014: warmup static miss");
    const uint64_t analysisWarm = mh::emu::DebugTopoAnalysisCalls();
    Check(analysisWarm == analysis3 + 1, "v01014: solo analisis del ms_hash static unico");

    const uint64_t hits5 = mh::emu::DebugTopoCacheStats(dev).first;
    std::vector<void*> otherStatic(staticPsos.begin() + 1, staticPsos.end());
    StaticPhaseResult autoStatic =
        RunStaticHitPhase(env, rootSimple.Get(), staticPsos[0], otherStatic, "auto-static");
    const uint64_t hits6 = mh::emu::DebugTopoCacheStats(dev).first;
    Check(hits6 > hits5, "v01014: static draws golpean Tier-0 Indexed");
    Check(autoStatic.hitsDelta > 0, "v01014: repeated static PSO hits TopologyCache");
    Check(autoStatic.fenceDelta == 0, "v01014: pure hit phase sin fence query COM");
    const uint64_t analysisStatic = mh::emu::DebugTopoAnalysisCalls();
    Check(analysisStatic == analysisWarm,
          "v01014: PSOs con mismo ms_hash reutilizan analisis cacheado");
    Check(hits4 <= hits5, "v01014: hits4 <= hits5");

    // (D) Paridad de pixeles static con TOPO off.
    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    StaticPhaseResult offStatic =
        RunStaticHitPhase(env, rootSimple.Get(), staticPsos[0], otherStatic, "off-static");
    Check(autoStatic.pixels == offStatic.pixels,
          "v01014: pixeles static auto vs off identicos");

    // (E) Microbench CPU auto vs off (draws directos estaticos repetidos).
    mh::emu::SetTopoCacheEnabledOverrideForTest(1);
    constexpr int kBenchN = 128;
    {
        const mh::emu::EmuClOps cops = ClOps();
        std::vector<ClRec> warm2;
        warm2.push_back(MakeCl(env, rootSimple.Get(), staticPsos[0], nullptr, "bench-warm"));
        if (warm2[0].cl == nullptr) {
            ResetTestOverrides();
            TeardownEnv(env);
            return 1;
        }
        ID3D12GraphicsCommandList* gcl =
            static_cast<ID3D12GraphicsCommandList*>(warm2[0].cl.Get());
        const UINT consts[4] = {64, 126, 100, 21};
        SetGfxConsts(gcl, consts);
        const char* reason = nullptr;
        const bool drawn =
            mh::emu::HandleDispatchMeshReason(warm2[0].cl.Get(), 1, 1, 1, cops, &reason);
        Check(drawn && reason && std::string(reason) == "none", "v01014: bench warmup");
        SubmitCls(env, warm2, 1, "bench-warm");
    }
    const double autoUs =
        BenchDispatchLoop(env, rootSimple.Get(), staticPsos[0], kBenchN, "bench-auto");
    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    const double offUs =
        BenchDispatchLoop(env, rootSimple.Get(), staticPsos[0], kBenchN, "bench-off");
    mh::emu::SetTopoCacheEnabledOverrideForTest(1);
    const double autoPer = autoUs / static_cast<double>(kBenchN);
    const double offPer = offUs / static_cast<double>(kBenchN);
    Check(autoUs <= offUs * 2.5 + 2000.0, "v01014: microbench auto vs off en margen");

    Check(mh::emu::DebugIndirectSkipCount() == skipBefore, "v01014: indirect skip final");
    Check(mh::emu::DebugScratchClamped() == 0, "v01014: scratch_clamped final");
    Check(mh::emu::DebugScratchAllocFailed() == 0, "v01014: scratch_alloc_failed == 0");
    const HRESULT rr = dev->GetDeviceRemovedReason();
    Check(SUCCEEDED(rr), "v01014: device_removed_reason == 0");
    CheckIqClean(env.iq.Get(), "v01014_topo_auto_jason_parity");

    const uint64_t hitsFinal = mh::emu::DebugTopoCacheStats(dev).first;
    std::printf("%s: OK pso_count=%d mixed_misses=%llu analysis_total=%llu dyn_skips=%llu "
                "cl_skips=%llu queue_pushes=0 static_hits=%llu bench_auto=%.3fus "
                "bench_off=%.3fus infoqueue=0/0\n",
                testName, totalPsos,
                static_cast<unsigned long long>(misses3 - cache0.second),
                static_cast<unsigned long long>(analysisStatic),
                static_cast<unsigned long long>(dynDelta),
                static_cast<unsigned long long>(clDelta),
                static_cast<unsigned long long>(hitsFinal >= hits5 ? hitsFinal - hits5 : 0),
                autoPer, offPer);

    if (sig) sig->Release();
    mh::emu::ResetTopoDynamicStatsForTest();
    mh::emu::DebugResetScratchStats();
    mh::emu::ResetTopoAnalysisStatsForTest();
    ResetTestOverrides();
    TeardownEnv(env);
    if (g_failures == 0) return 0;
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, g_failures);
    return 1;
}
#endif
