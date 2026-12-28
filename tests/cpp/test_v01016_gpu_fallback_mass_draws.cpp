// Test GPU real (v0.10.16): muchos draws FALLBACK directos/indirectos en CLs
// paralelas (8x300=2400) mantenidas cerradas/sin submit hasta que todas
// terminan. Fase 1 con Debug Layer (paridad de pixeles por draw, readback slot
// propio, stall guard); Fase 2 en proceso hijo sin Debug Layer (throughput,
// 3 pasadas por modo, mediana wall < 5.0 us/draw).
#include "test_v0101x_gpu_common.h"

#include <array>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>

#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC)
int test_v01016_gpu_fallback_mass_draws_main() {
    std::printf("gpu_v01016_fallback_mass_draws_multi_cl_debug_layer: SKIP (built sin DXIL/DXC)\n");
    return 0;
}
int test_v01016_gpu_fallback_mass_timing_main(const wchar_t*) {
    std::printf("gpu_v01016_fallback_mass_timing: SKIP (built sin DXIL/DXC)\n");
    return 0;
}
#else
namespace {

using namespace mh::v01015gpu;

constexpr int kMassThreads = 8;
constexpr int kMassPerCl = 300;
constexpr int kTotalDraws = kMassThreads * kMassPerCl;
constexpr int kTimingPasses = 3;
constexpr double kDebugStallGuardUsPerDraw = 1000.0;
constexpr double kTimingBudgetUsPerDraw = 5.0;
constexpr uint64_t kScratchPoolLimitBytes = 96ull << 20;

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

struct PerThread {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList6> cl;
    ComPtr<ID3D12Resource> rt;
    ComPtr<ID3D12Resource> rb;
    ComPtr<ID3D12Resource> args;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    bool ok = true;
    int failDraw = -1;
    const char* failReason = nullptr;
    HRESULT closeHr = E_FAIL;
    double elapsedUs = 0.0;
    std::chrono::steady_clock::time_point started{};
    std::chrono::steady_clock::time_point finished{};
};

struct ScenarioStats {
    int threads = 0;
    int perCl = 0;
    double maxUsPerDraw = 0.0;
    double meanUsPerDraw = 0.0;
    double wallUsPerDraw = 0.0;
};

struct TimingResult {
    bool fusion = false;
    int threads = 0;
    int perCl = 0;
    double wallUsPerDraw = 0.0;
    double maxUsPerDraw = 0.0;
    double meanUsPerDraw = 0.0;
};

inline void ExpectedColor(int threadIdx, int draw, int perCl, uint32_t& r, uint32_t& g) {
    const uint32_t gidx = static_cast<uint32_t>(threadIdx * perCl + draw);
    r = gidx % 251u;
    g = (gidx / 251u + 37u) % 251u;
}

inline bool CreatePerThreadResources(GpuEnv& env, PerThread& p, int perCl, bool withReadback,
                                     const char* label) {
    p.rt = CreateTexRt(env.dev.Get(), label);
    if (withReadback) {
        p.rb = CreateBuffer(env.dev.Get(), static_cast<UINT64>(perCl) * kReadbackBytes,
                            D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, label);
    }
    p.rtvHeap = CreateRtvHeap(env.dev.Get(), p.rt.Get(), p.rtv, label);
    p.args = CreateUploadU32s(env.dev.Get(), {1u, 1u, 1u, 0u}, label);
    if (!CreateAllocAndCl(env, p.alloc, p.cl, label)) return false;
    return p.rt && p.rtvHeap && p.args && p.alloc && p.cl && (!withReadback || p.rb);
}

inline void SetupThreadCl(PerThread& p, ID3D12RootSignature* hostRs, void* pso) {
    ID3D12GraphicsCommandList6* cl6 = p.cl.Get();
    ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6);
    mh::track::OnCmdReset(cl6, nullptr);
    mh::track::OnCmdSetRootSignature(cl6, true, hostRs);
    gcl->SetGraphicsRootSignature(hostRs);
    mh::track::OnCmdSetPso(cl6, pso);
    gcl->SetPipelineState(static_cast<ID3D12PipelineState*>(pso));
    ClearRtAndViewport(gcl, p.rtv, nullptr, false, 0.0f);
}

void VerifyReadback(PerThread& p, int threadIdx, int perCl, const char* label) {
    const uint64_t total = static_cast<uint64_t>(perCl) * kReadbackBytes;
    const uint8_t* mapped = nullptr;
    const std::string lbl = std::string(label) + "/t" + std::to_string(threadIdx);
    if (!MapReadback(p.rb.Get(), total, &mapped, lbl.c_str())) return;
    for (int d = 0; d < perCl; ++d) {
        uint32_t r = 0, gr = 0;
        ExpectedColor(threadIdx, d, perCl, r, gr);
        for (uint32_t y = 0; y < kRtSize; ++y) {
            for (uint32_t x = 0; x < kRtSize; ++x) {
                const uint64_t off = static_cast<uint64_t>(d) * kReadbackBytes +
                                     static_cast<uint64_t>(y) * kReadbackRowPitch +
                                     static_cast<uint64_t>(x) * 4u;
                const int pr = mapped[off + 0];
                const int pg = mapped[off + 1];
                const int pb = mapped[off + 2];
                if (std::abs(pr - static_cast<int>(r)) > 1 ||
                    std::abs(pg - static_cast<int>(gr)) > 1 ||
                    std::abs(pb - 77) > 1) {
                    char buf[256];
                    std::snprintf(buf, sizeof buf,
                                  "%s: thread %d draw %d pixel (%u,%u) got=(%d,%d,%d) "
                                  "expected=(%u,%u,77)",
                                  label, threadIdx, d, x, y, pr, pg, pb, r, gr);
                    Check(false, buf);
                    UnmapReadback(p.rb.Get());
                    return;
                }
            }
        }
    }
    UnmapReadback(p.rb.Get());
}void CleanupPartial(std::vector<PerThread>& per) {
    for (auto& p : per) {
        if (p.cl) DestroyClState(p.cl.Get());
    }
    per.clear();
}

ScenarioStats RunScenario(GpuEnv& env, ID3D12RootSignature* hostRs, void* pso,
                          ID3D12CommandSignature* sig, int threads, int perCl, bool fusion,
                          const char* label) {
    ScenarioStats out;
    out.threads = threads;
    out.perCl = perCl;
    mh::emu::SetBarrierFusionOverrideForTest(fusion ? 1 : 0);
    mh::emu::DebugResetScratchStats();
    const uint64_t skipBefore = mh::emu::DebugIndirectSkipCount();
    const mh::emu::EmuClOps cops = ClOps();

    std::vector<PerThread> per(static_cast<size_t>(threads));
    for (int i = 0; i < threads; ++i) {
        if (!CreatePerThreadResources(env, per[static_cast<size_t>(i)], perCl, true, label)) {
            Check(false, "mass debug: crear recursos por thread");
            CleanupPartial(per);
            return out;
        }
    }

    SpinBarrier barrier(threads);
    const auto wallStart = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(threads));
    for (int idx = 0; idx < threads; ++idx) {
        workers.emplace_back([&, idx]() {
            PerThread& p = per[static_cast<size_t>(idx)];
            ID3D12GraphicsCommandList6* cl6 = p.cl.Get();
            ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6);
            SetupThreadCl(p, hostRs, pso);
            barrier.wait();
            const auto t0 = std::chrono::steady_clock::now();
            for (int d = 0; d < perCl; ++d) {
                uint32_t r = 0, gr = 0;
                ExpectedColor(idx, d, perCl, r, gr);
                const UINT vals[4] = {0u, 0u, r, gr};
                SetGfxConsts(gcl, vals);
                const char* reason = nullptr;
                bool ok = false;
                if ((d & 1) == 0) {
                    ok = mh::emu::HandleDispatchMeshReason(cl6, 1, 1, 1, cops, &reason);
                } else {
                    ok = mh::emu::HandleExecuteIndirectMeshReason(cl6, sig, 1, p.args.Get(), 0,
                                                                  nullptr, 0, cops, &reason);
                }
                if (!ok || !reason || std::strcmp(reason, "none") != 0) {
                    p.ok = false;
                    p.failDraw = d;
                    p.failReason = reason;
                    break;
                }
                mh::emu::FlushEmuStateIfActive(gcl, cops);
                CopyRtToReadbackAt(gcl, p.rt.Get(), p.rb.Get(),
                                   static_cast<uint64_t>(d) * kReadbackBytes);
            }
            const auto t1 = std::chrono::steady_clock::now();
            p.elapsedUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
            p.closeHr = gcl->Close();
        });
    }
    for (auto& t : workers) t.join();
    const auto wallEnd = std::chrono::steady_clock::now();
    const double wallUs = std::chrono::duration<double, std::micro>(wallEnd - wallStart).count();

    std::vector<double> perThreadUs;
    perThreadUs.reserve(static_cast<size_t>(threads));
    for (int idx = 0; idx < threads; ++idx) {
        PerThread& p = per[static_cast<size_t>(idx)];
        if (!p.ok) {
            char buf[256];
            std::snprintf(buf, sizeof buf, "%s: thread %d draw %d no emulado reason=%s", label,
                          idx, p.failDraw, p.failReason ? p.failReason : "(null)");
            Check(false, buf);
        }
        CheckS(SUCCEEDED(p.closeHr), std::string(label) + ": thread Close");
        perThreadUs.push_back(p.elapsedUs / static_cast<double>(perCl));
    }
    {
        double maxUs = 0.0;
        double sumUs = 0.0;
        for (double v : perThreadUs) {
            if (v > maxUs) maxUs = v;
            sumUs += v;
        }
        out.maxUsPerDraw = maxUs;
        out.meanUsPerDraw = perThreadUs.empty() ? 0.0 : sumUs / static_cast<double>(perThreadUs.size());
        out.wallUsPerDraw =
            threads > 0 && perCl > 0
                ? wallUs / static_cast<double>(threads * perCl)
                : 0.0;
    }

    std::vector<ID3D12CommandList*> lists;
    lists.reserve(static_cast<size_t>(threads));
    for (auto& p : per) lists.push_back(static_cast<ID3D12CommandList*>(p.cl.Get()));
    SubmitLists(env.queue.Get(), lists.data(), static_cast<UINT>(lists.size()));
    ComPtr<ID3D12Fence> fence;
    const HRESULT fhr =
        env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(fhr) && fence != nullptr, std::string(label) + ": CreateFence");
    if (fence) SignalAndWait(env, fence.Get(), 1, label);
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    CheckS(SUCCEEDED(rr), std::string(label) + ": device no removido");
    Check(mh::emu::DebugIndirectSkipCount() == skipBefore,
          "mass debug: indirect skip delta == 0");
    Check(mh::emu::DebugScratchClamped() == 0, "mass debug: scratch_clamped == 0");
    Check(mh::emu::DebugScratchAllocFailed() == 0, "mass debug: scratch_alloc_failed == 0");
    const uint64_t scratchBytes = mh::emu::DebugScratchTotalBytes(env.dev.Get());
    Check(scratchBytes <= kScratchPoolLimitBytes,
          "mass debug: scratch pool total <= 96 MiB");
    CheckIqClean(env.iq.Get(), label);

    for (int idx = 0; idx < threads; ++idx) {
        VerifyReadback(per[static_cast<size_t>(idx)], idx, perCl, label);
    }
    for (auto& p : per) DestroyClState(p.cl.Get());
    per.clear();
    return out;
}

TimingResult RunTimingScenario(GpuEnv& env, ID3D12RootSignature* hostRs, void* pso,
                               ID3D12CommandSignature* sig, int threads, int perCl, bool fusion,
                               const char* label) {
    TimingResult out;
    out.fusion = fusion;
    out.threads = threads;
    out.perCl = perCl;
    mh::emu::SetBarrierFusionOverrideForTest(fusion ? 1 : 0);
    mh::emu::DebugResetScratchStats();
    const uint64_t skipBefore = mh::emu::DebugIndirectSkipCount();
    const mh::emu::EmuClOps cops = ClOps();

    std::vector<PerThread> per(static_cast<size_t>(threads));
    for (int i = 0; i < threads; ++i) {
        if (!CreatePerThreadResources(env, per[static_cast<size_t>(i)], perCl, false, label)) {
            Check(false, "mass timing: crear recursos por thread");
            CleanupPartial(per);
            return out;
        }
    }

    SpinBarrier barrier(threads);
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(threads));
    for (int idx = 0; idx < threads; ++idx) {
        workers.emplace_back([&, idx]() {
            PerThread& p = per[static_cast<size_t>(idx)];
            ID3D12GraphicsCommandList6* cl6 = p.cl.Get();
            ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6);
            SetupThreadCl(p, hostRs, pso);
            barrier.wait();
            p.started = std::chrono::steady_clock::now();
            for (int d = 0; d < perCl; ++d) {
                uint32_t r = 0, gr = 0;
                ExpectedColor(idx, d, perCl, r, gr);
                const UINT vals[4] = {0u, 0u, r, gr};
                SetGfxConsts(gcl, vals);
                const char* reason = nullptr;
                bool ok = false;
                if ((d & 1) == 0) {
                    ok = mh::emu::HandleDispatchMeshReason(cl6, 1, 1, 1, cops, &reason);
                } else {
                    ok = mh::emu::HandleExecuteIndirectMeshReason(cl6, sig, 1, p.args.Get(), 0,
                                                                  nullptr, 0, cops, &reason);
                }
                if (p.ok && (!ok || !reason || std::strcmp(reason, "none") != 0)) {
                    p.ok = false;
                    p.failDraw = d;
                    p.failReason = reason;
                }
            }
            p.finished = std::chrono::steady_clock::now();
            p.elapsedUs = std::chrono::duration<double, std::micro>(p.finished - p.started).count();
            mh::emu::FlushEmuStateIfActive(gcl, cops);
            p.closeHr = gcl->Close();
        });
    }
    for (auto& t : workers) t.join();

    auto phaseStart = per[0].started;
    auto phaseEnd = per[0].finished;
    for (int idx = 0; idx < threads; ++idx) {
        PerThread& p = per[static_cast<size_t>(idx)];
        if (!p.ok) {
            char buf[256];
            std::snprintf(buf, sizeof buf, "%s: thread %d draw %d no emulado reason=%s", label,
                          idx, p.failDraw, p.failReason ? p.failReason : "(null)");
            Check(false, buf);
        }
        CheckS(SUCCEEDED(p.closeHr), std::string(label) + ": thread Close");
        if (p.started < phaseStart) phaseStart = p.started;
        if (p.finished > phaseEnd) phaseEnd = p.finished;
    }
    const double wallUs =
        std::chrono::duration<double, std::micro>(phaseEnd - phaseStart).count();

    std::vector<double> perThreadUs;
    perThreadUs.reserve(static_cast<size_t>(threads));
    for (int idx = 0; idx < threads; ++idx) {
        perThreadUs.push_back(per[static_cast<size_t>(idx)].elapsedUs /
                              static_cast<double>(perCl));
    }
    {
        double maxUs = 0.0;
        double sumUs = 0.0;
        for (double v : perThreadUs) {
            if (v > maxUs) maxUs = v;
            sumUs += v;
        }
        out.maxUsPerDraw = maxUs;
        out.meanUsPerDraw =
            perThreadUs.empty() ? 0.0 : sumUs / static_cast<double>(perThreadUs.size());
        out.wallUsPerDraw = threads > 0 && perCl > 0
                                ? wallUs / static_cast<double>(threads * perCl)
                                : 0.0;
    }

    std::vector<ID3D12CommandList*> lists;
    lists.reserve(static_cast<size_t>(threads));
    for (auto& p : per) lists.push_back(static_cast<ID3D12CommandList*>(p.cl.Get()));
    SubmitLists(env.queue.Get(), lists.data(), static_cast<UINT>(lists.size()));
    ComPtr<ID3D12Fence> fence;
    const HRESULT fhr =
        env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(fhr) && fence != nullptr, std::string(label) + ": CreateFence");
    if (fence) SignalAndWait(env, fence.Get(), 1, label);
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    CheckS(SUCCEEDED(rr), std::string(label) + ": device no removido");
    Check(mh::emu::DebugIndirectSkipCount() == skipBefore,
          "mass timing: indirect skip delta == 0");
    Check(mh::emu::DebugScratchClamped() == 0, "mass timing: scratch_clamped == 0");
    Check(mh::emu::DebugScratchAllocFailed() == 0, "mass timing: scratch_alloc_failed == 0");
    const uint64_t scratchBytes = mh::emu::DebugScratchTotalBytes(env.dev.Get());
    Check(scratchBytes <= kScratchPoolLimitBytes, "mass timing: scratch pool total <= 96 MiB");

    for (auto& p : per) DestroyClState(p.cl.Get());
    per.clear();
    return out;
}

double Median3(double a, double b, double c) {
    std::array<double, 3> v = {a, b, c};
    std::sort(v.begin(), v.end());
    return v[1];
}

void WarmUpTimingDevice(GpuEnv& env, ID3D12RootSignature* hostRs, void* pso,
                        ID3D12CommandSignature* sig, const char* label) {
    mh::emu::SetBarrierFusionOverrideForTest(0);
    const mh::emu::EmuClOps cops = ClOps();
    PerThread p;
    if (!CreatePerThreadResources(env, p, 4, false, label)) {
        Check(false, "mass timing warmup: recursos");
        if (p.cl) DestroyClState(p.cl.Get());
        return;
    }
    ID3D12GraphicsCommandList6* cl6 = p.cl.Get();
    ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6);
    SetupGraphics(env, gcl, hostRs, pso, nullptr, label);
    ClearRtAndViewport(gcl, p.rtv, nullptr, false, 0.0f);
    for (int d = 0; d < 4; ++d) {
        uint32_t r = 0, gr = 0;
        ExpectedColor(0, d, 4, r, gr);
        const UINT vals[4] = {0u, 0u, r, gr};
        SetGfxConsts(gcl, vals);
        const char* reason = nullptr;
        bool ok = false;
        if ((d & 1) == 0) {
            ok = mh::emu::HandleDispatchMeshReason(cl6, 1, 1, 1, cops, &reason);
        } else {
            ok = mh::emu::HandleExecuteIndirectMeshReason(cl6, sig, 1, p.args.Get(), 0, nullptr,
                                                          0, cops, &reason);
        }
        Check(ok && reason && std::strcmp(reason, "none") == 0,
              "mass timing warmup: draw emulado reason=none");
    }
    mh::emu::FlushEmuStateIfActive(gcl, cops);
    ComPtr<ID3D12Fence> fence;
    const HRESULT fhr =
        env.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(fhr) && fence != nullptr, "mass timing warmup: CreateFence");
    const HRESULT chr = gcl->Close();
    CheckS(SUCCEEDED(chr), "mass timing warmup: Close");
    ID3D12CommandList* lists[1] = {static_cast<ID3D12CommandList*>(gcl)};
    SubmitLists(env.queue.Get(), lists, 1);
    if (fence) SignalAndWait(env, fence.Get(), 1, "mass timing warmup");
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    CheckS(SUCCEEDED(rr), "mass timing warmup: device no removido");
    DestroyClState(cl6);
}
std::string SimpleTrim(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

struct ParsedTiming {
    bool fusion = false;
    int threads = 0;
    int perCl = 0;
    int passes = 0;
    double wall = 0.0;
    double max = 0.0;
    double mean = 0.0;
    bool hasFusion = false;
    bool hasThreads = false;
    bool hasPerCl = false;
    bool hasPasses = false;
    bool hasWall = false;
    bool hasMax = false;
    bool hasMean = false;
};

bool ParseIntToken(const std::string& s, int& out) {
    if (s.empty()) return false;
    char* endp = nullptr;
    const long v = std::strtol(s.c_str(), &endp, 10);
    if (!endp || *endp != '\0') return false;
    out = static_cast<int>(v);
    return true;
}

bool ParseDoubleToken(const std::string& s, double& out) {
    if (s.empty()) return false;
    char* endp = nullptr;
    const double v = std::strtod(s.c_str(), &endp);
    if (!endp || *endp != '\0') return false;
    out = v;
    return true;
}

bool ParseTimingText(const std::string& text, std::vector<ParsedTiming>& out) {
    out.clear();
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = SimpleTrim(line);
        if (t.empty()) continue;
        std::istringstream ls(t);
        std::string tok;
        ParsedTiming rec;
        bool bad = false;
        while (ls >> tok) {
            const size_t eq = tok.find('=');
            if (eq == std::string::npos) {
                bad = true;
                break;
            }
            const std::string k = tok.substr(0, eq);
            const std::string v = tok.substr(eq + 1);
            if (k == "fusion") {
                if (v == "1") rec.fusion = true;
                else if (v == "0") rec.fusion = false;
                else { bad = true; break; }
                rec.hasFusion = true;
            } else if (k == "threads") {
                if (!ParseIntToken(v, rec.threads)) { bad = true; break; }
                rec.hasThreads = true;
            } else if (k == "per_cl") {
                if (!ParseIntToken(v, rec.perCl)) { bad = true; break; }
                rec.hasPerCl = true;
            } else if (k == "passes") {
                if (!ParseIntToken(v, rec.passes)) { bad = true; break; }
                rec.hasPasses = true;
            } else if (k == "wall_us_per_draw") {
                if (!ParseDoubleToken(v, rec.wall)) { bad = true; break; }
                rec.hasWall = true;
            } else if (k == "max_us_per_draw") {
                if (!ParseDoubleToken(v, rec.max)) { bad = true; break; }
                rec.hasMax = true;
            } else if (k == "mean_us_per_draw") {
                if (!ParseDoubleToken(v, rec.mean)) { bad = true; break; }
                rec.hasMean = true;
            } else {
                bad = true;
                break;
            }
        }
        if (bad || !rec.hasFusion || !rec.hasThreads || !rec.hasPerCl || !rec.hasWall ||
            !rec.hasMax || !rec.hasMean) {
            return false;
        }
        out.push_back(rec);
    }
    return true;
}

bool SpawnTimingHelper(const std::filesystem::path& resultPath, int& exitCode) {
    wchar_t exePath[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        Check(false, "mass: GetModuleFileNameW");
        return false;
    }
    std::error_code ec;
    std::filesystem::remove(resultPath, ec);
    std::wstring cmd = L"\"" + std::wstring(exePath) +
                       L"\" --gpu-v01016-fallback-mass-timing \"" + resultPath.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si,
                        &pi)) {
        Check(false, "mass: CreateProcessW timing helper");
        return false;
    }
    const DWORD w = WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    const BOOL got = GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (w != WAIT_OBJECT_0 || !got) {
        Check(false, "mass: esperar proceso timing helper");
        return false;
    }
    exitCode = static_cast<int>(code);
    return true;
}

}  // namespace

int test_v01016_gpu_fallback_mass_timing_main(const wchar_t* resultPath) {
    const char* testName = "gpu_v01016_fallback_mass_timing";
    if (!resultPath || !*resultPath) return 2;
    g_failures = 0;
    GpuEnv env;
    GpuEnvOptions opt;
    opt.enableDebug = false;
    opt.capture = false;
    opt.packedAttrOff = true;
    if (!SetupEnv(testName, L"masstim", opt, env)) return 0;

    // Confirmar que el device de timing realmente no tiene Debug Layer.
    ComPtr<ID3D12InfoQueue> probe;
    const HRESULT qhr = env.dev->QueryInterface(__uuidof(ID3D12InfoQueue),
                                                reinterpret_cast<void**>(probe.GetAddressOf()));
    if (SUCCEEDED(qhr) && probe) {
        Check(false, "timing helper: device no debe exponer ID3D12InfoQueue");
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    mh::emu::SetScratchPoolMbOverrideForTest(96);
    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    mh::emu::DebugResetScratchStats();

    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::string derr, ierr;
    std::vector<uint8_t> msDxil, psDxil;
    bool compiled = CompileHlsl(kMsWaveFullquad, L"ms_6_5", msDxil, derr) &&
                    CompileHlsl(kPsCommonColorFromNrm, L"ps_6_5", psDxil, derr);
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
    std::string msLl;
    if (mh::dxil::dxc::Disassemble(msDxil, &msLl, &ierr) != 0 || msLl.empty()) {
        CheckS(false, std::string("disassemble MS: ") + ierr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    const auto blocker = mh::dxil::ir::VsModeBlocker(msLl);
    Check(blocker.has_value() &&
              (blocker->find("wave") != std::string::npos ||
               blocker->find("barrier") != std::string::npos),
          "timing helper: MS wave-blocked (FALLBACK)");

    void* meshPso = CreateMeshPso(env, hostRs.Get(), msDxil, psDxil, "timing pso");
    ID3D12CommandSignature* sig = CreateMeshSignature(env, nullptr, 12, "timing sig");
    if (!meshPso || !sig) {
        if (sig) sig->Release();
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    WarmUpTimingDevice(env, hostRs.Get(), meshPso, sig, "v01016_timing_warmup");

    std::vector<TimingResult> results;
    for (int fi = 0; fi < 2; ++fi) {
        const bool fusion = (fi == 0);
        const char* tag = fusion ? "v01016_timing_fusion_on" : "v01016_timing_fusion_off";
        TimingResult samples[3];
        for (int pass = 0; pass < kTimingPasses; ++pass) {
            char lbl[96];
            std::snprintf(lbl, sizeof lbl, "%s_pass%d", tag, pass + 1);
            samples[pass] = RunTimingScenario(env, hostRs.Get(), meshPso, sig, kMassThreads,
                                              kMassPerCl, fusion, lbl);
        }
        TimingResult med;
        med.fusion = fusion;
        med.threads = kMassThreads;
        med.perCl = kMassPerCl;
        med.wallUsPerDraw = Median3(samples[0].wallUsPerDraw, samples[1].wallUsPerDraw,
                                    samples[2].wallUsPerDraw);
        med.maxUsPerDraw =
            Median3(samples[0].maxUsPerDraw, samples[1].maxUsPerDraw, samples[2].maxUsPerDraw);
        med.meanUsPerDraw = Median3(samples[0].meanUsPerDraw, samples[1].meanUsPerDraw,
                                    samples[2].meanUsPerDraw);
        std::printf("%s samples fusion=%d wall=[%.3f, %.3f, %.3f] max=[%.3f, %.3f, %.3f] "
                    "mean=[%.3f, %.3f, %.3f]\n",
                    tag, fusion ? 1 : 0, samples[0].wallUsPerDraw, samples[1].wallUsPerDraw,
                    samples[2].wallUsPerDraw, samples[0].maxUsPerDraw, samples[1].maxUsPerDraw,
                    samples[2].maxUsPerDraw, samples[0].meanUsPerDraw, samples[1].meanUsPerDraw,
                    samples[2].meanUsPerDraw);
        results.push_back(med);
    }

    std::ofstream ofs(std::filesystem::path(resultPath), std::ios::binary | std::ios::trunc);
    ofs << std::fixed << std::setprecision(6);
    for (const auto& r : results) {
        ofs << "fusion=" << (r.fusion ? 1 : 0) << " threads=" << r.threads
            << " per_cl=" << r.perCl << " passes=" << kTimingPasses
            << " wall_us_per_draw=" << r.wallUsPerDraw
            << " max_us_per_draw=" << r.maxUsPerDraw
            << " mean_us_per_draw=" << r.meanUsPerDraw << "\n";
    }
    const bool writeOk = ofs.good();
    ofs.close();
    Check(writeOk && std::filesystem::exists(std::filesystem::path(resultPath)),
          "timing helper: escribir archivo de resultados");

    if (sig) sig->Release();
    ResetTestOverrides();
    TeardownEnv(env);
    if (g_failures == 0) {
        std::printf("%s: OK results=2 passes=%d\n", testName, kTimingPasses);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, g_failures);
    return 1;
}

int test_v01016_gpu_fallback_mass_draws_main() {
    const char* testName = "gpu_v01016_fallback_mass_draws_multi_cl_debug_layer";
    g_failures = 0;
    GpuEnv env;
    GpuEnvOptions opt;
    opt.enableDebug = true;
    opt.capture = false;
    opt.packedAttrOff = true;
    if (!SetupEnv(testName, L"mass", opt, env)) return 0;

    mh::emu::SetScratchPoolMbOverrideForTest(96);
    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    mh::emu::DebugResetScratchStats();

    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::string derr, ierr;
    std::vector<uint8_t> msDxil, psDxil;
    bool compiled = CompileHlsl(kMsWaveFullquad, L"ms_6_5", msDxil, derr) &&
                    CompileHlsl(kPsCommonColorFromNrm, L"ps_6_5", psDxil, derr);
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
    std::string msLl;
    if (mh::dxil::dxc::Disassemble(msDxil, &msLl, &ierr) != 0 || msLl.empty()) {
        CheckS(false, std::string("disassemble MS: ") + ierr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    const auto blocker = mh::dxil::ir::VsModeBlocker(msLl);
    Check(blocker.has_value() &&
              (blocker->find("wave") != std::string::npos ||
               blocker->find("barrier") != std::string::npos),
          "mass: MS wave-blocked (FALLBACK)");

    void* meshPso = CreateMeshPso(env, hostRs.Get(), msDxil, psDxil, "mass pso");
    ID3D12CommandSignature* sig = CreateMeshSignature(env, nullptr, 12, "mass sig");
    if (!meshPso || !sig) {
        if (sig) sig->Release();
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    // Fase 1: Debug Layer (correccion/paridad), fusion on y off.
    const uint64_t globalSkipBefore = mh::emu::DebugIndirectSkipCount();
    ScenarioStats stats[2];
    for (int fi = 0; fi < 2; ++fi) {
        const bool fusion = (fi == 0);
        const char* tag = fusion ? "v01016_mass_fusion_on" : "v01016_mass_fusion_off";
        stats[fi] = RunScenario(env, hostRs.Get(), meshPso, sig, kMassThreads, kMassPerCl, fusion,
                                tag);
        std::printf("%s [Debug Layer, correctness only]: threads=%d draws_per_cl=%d "
                    "total_draws=%d max_us_per_draw=%.2f mean_us_per_draw=%.2f "
                    "wall_us_per_draw=%.2f\n",
                    tag, kMassThreads, kMassPerCl, kTotalDraws, stats[fi].maxUsPerDraw,
                    stats[fi].meanUsPerDraw, stats[fi].wallUsPerDraw);
    }
    Check(stats[0].threads == kMassThreads && stats[0].perCl == kMassPerCl &&
              stats[1].threads == kMassThreads && stats[1].perCl == kMassPerCl,
          "mass: 8 threads x 300 draws");
    for (int i = 0; i < 2; ++i) {
        Check(stats[i].maxUsPerDraw < kDebugStallGuardUsPerDraw,
              "mass: stall guard max_us_per_draw < 1000");
    }

    // Fase 2: throughput real en proceso hijo sin Debug Layer.
    const std::filesystem::path resultPath = env.tempRoot / L"timing_results.txt";
    int childExit = -1;
    const bool spawned = SpawnTimingHelper(resultPath, childExit);
    Check(spawned && childExit == 0, "mass: timing helper salida 0");
    std::string timingText;
    {
        std::ifstream ifs(resultPath, std::ios::binary);
        if (ifs) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            timingText = ss.str();
        }
    }
    std::vector<ParsedTiming> parsed;
    const bool parseOk = ParseTimingText(timingText, parsed);
    Check(parseOk, "mass: parsear resultados de timing");
    Check(parsed.size() == 2, "mass: 2 resultados timing (on/off)");
    bool haveOn = false, haveOff = false;
    double tOnWall = 0.0, tOffWall = 0.0;
    for (const auto& t : parsed) {
        if (t.fusion) {
            haveOn = true;
            tOnWall = t.wall;
        } else {
            haveOff = true;
            tOffWall = t.wall;
        }
    }
    Check(haveOn && haveOff, "mass: timing cubre fusion on y off");
    for (const auto& t : parsed) {
        Check(t.threads == kMassThreads && t.perCl == kMassPerCl,
              "mass timing: threads=8 per_cl=300");
        Check(t.hasPasses && t.passes == kTimingPasses, "mass timing: passes=3");
        Check(t.wall < kTimingBudgetUsPerDraw, "mass timing: wall_us_per_draw < 5.0");
        std::printf("gpu_v01016_fallback_mass_draws timing [no Debug Layer]: fusion=%d "
                    "threads=%d draws_per_cl=%d total_draws=%d wall_us_per_draw=%.3f "
                    "max_us_per_draw=%.3f mean_us_per_draw=%.3f\n",
                    t.fusion ? 1 : 0, t.threads, t.perCl, t.threads * t.perCl, t.wall,
                    t.max, t.mean);
    }

    Check(mh::emu::DebugIndirectSkipCount() == globalSkipBefore,
          "mass: indirect skip delta global == 0");
    Check(mh::emu::DebugScratchClamped() == 0, "mass: global scratch_clamped == 0");
    Check(mh::emu::DebugScratchAllocFailed() == 0, "mass: global scratch_alloc_failed == 0");
    const uint64_t poolBytes = mh::emu::DebugScratchTotalBytes(env.dev.Get());
    Check(poolBytes <= kScratchPoolLimitBytes, "mass: debug_scratch_total_bytes <= 96 MiB");
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    Check(SUCCEEDED(rr), "mass: device_removed_reason == 0");
    CheckIqClean(env.iq.Get(), "v01016_fallback_mass_draws");

    const int failures = g_failures;
    if (failures == 0) {
        std::printf("%s: OK threads=%d draws=%d debug_layer_on_max=%.2f "
                    "debug_layer_off_max=%.2f debug_layer_on_mean=%.2f "
                    "debug_layer_off_mean=%.2f debug_layer_on_wall=%.2f "
                    "debug_layer_off_wall=%.2f timing_on_wall_median3=%.3f "
                    "timing_off_wall_median3=%.3f skip=0 clamped=0 alloc_failed=0 "
                    "pool_bytes=%llu infoqueue=0/0\n",
                    testName, kMassThreads, kTotalDraws, stats[0].maxUsPerDraw,
                    stats[1].maxUsPerDraw, stats[0].meanUsPerDraw, stats[1].meanUsPerDraw,
                    stats[0].wallUsPerDraw, stats[1].wallUsPerDraw, tOnWall, tOffWall,
                    static_cast<unsigned long long>(poolBytes));
    } else {
        std::fprintf(stderr, "%s: %d fallo(s)\n", testName, failures);
    }

    if (sig) sig->Release();
    ResetTestOverrides();
    TeardownEnv(env);
    return failures == 0 ? 0 : 1;
}
#endif


