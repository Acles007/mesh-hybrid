// Test GPU real con Debug Layer (v0.10.16): linkage FALLBACK VS/PS.
// Fuerza un layout "in-order" de la firma de entrada PS (TEXCOORD9 en r6.w)
// que DXC no emite para el VS generado; verifica que HandleCreateMeshPipelineState
// realinea la firma y el PSO FALLBACK crea sin id=660, con pixeles exactos.
#include "test_v0101x_gpu_common.h"

#include <cctype>
#include <sstream>
#include <unordered_map>

#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC)
int test_v01016_gpu_fallback_pso_linkage_main() {
    std::printf("gpu_v01016_fallback_pso_linkage_debug_layer: SKIP (built sin DXIL/DXC)\n");
    return 0;
}
#else
namespace {

using namespace mh::v01015gpu;

const char* kMsWaveFullquad = R"HLSL(
struct VSOut {
    float4 pos : SV_Position;
    float4 c0 : COLOR0;
    float4 c1 : COLOR1;
    float4 t0 : TEXCOORD0;
    float3 t1 : TEXCOORD1;
    float4 t4 : TEXCOORD4;
    float3 t3 : TEXCOORD3;
    float  t9 : TEXCOORD9;
    float2 t7 : TEXCOORD7;
    float4 t10 : TEXCOORD10;
};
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
        v.c0 = float4(11.0 / 255.0, 0.0, 0.0, 0.0);
        v.c1 = float4(22.0 / 255.0, 0.0, 0.0, 0.0);
        v.t0 = float4(33.0 / 255.0, 0.0, 0.0, 0.0);
        v.t1 = float3(44.0 / 255.0, 0.0, 0.0);
        v.t4 = float4(55.0 / 255.0, 0.0, 0.0, 0.0);
        v.t3 = float3(66.0 / 255.0, 0.0, 0.0);
        v.t9 = (77.0 + float(lane)) / 255.0;
        v.t7 = float2(88.0 / 255.0, 99.0 / 255.0);
        v.t10 = float4(111.0 / 255.0, 0.0, 0.0, 0.0);
        verts[gtid] = v;
    }
    if (gtid < 2u) {
        tris[gtid] = ((gtid & 1u) == 0u) ? uint3(0, 1, 2) : uint3(2, 1, 3);
    }
}
)HLSL";

const char* kPsLinkage = R"HLSL(
struct PSIn {
    float4 pos : SV_Position;
    float4 c0 : COLOR0;
    float4 c1 : COLOR1;
    float4 t0 : TEXCOORD0;
    float3 t1 : TEXCOORD1;
    float4 t4 : TEXCOORD4;
    float3 t3 : TEXCOORD3;
    float  t9 : TEXCOORD9;
    float2 t7 : TEXCOORD7;
    float4 t10 : TEXCOORD10;
};
float4 main(PSIn i) : SV_Target {
    return float4(i.t4.x, i.t9, i.t7.y, 1.0);
}
)HLSL";

std::string Trim(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> SplitCommaTrim(const std::string& inner) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        const size_t pos = inner.find(',', start);
        if (pos == std::string::npos) {
            out.push_back(Trim(inner.substr(start)));
            break;
        }
        out.push_back(Trim(inner.substr(start, pos - start)));
        start = pos + 1;
    }
    return out;
}

bool StripNodeBody(const std::string& body, std::string& inner) {
    const std::string t = Trim(body);
    if (t.size() < 3 || t.compare(0, 2, "!{") != 0 || t.back() != '}') return false;
    inner = t.substr(2, t.size() - 3);
    return true;
}

std::string ForcePsInputReg(const std::string& ll, const std::string& name, long long semIdx,
                            long long startRow, long long startCol, bool& ok) {
    ok = false;
    std::unordered_map<long long, long long> semVals;
    // Primera pasada: metadatos escalares !id = !{i32 v}.
    {
        std::istringstream in(ll);
        std::string ln;
        while (std::getline(in, ln)) {
            if (!ln.empty() && ln.back() == '\r') ln.pop_back();
            if (ln.empty() || ln[0] != '!') continue;
            const size_t eq = ln.find(" = ", 1);
            if (eq == std::string::npos) continue;
            const std::string idStr = Trim(ln.substr(1, eq - 1));
            if (idStr.empty()) continue;
            char* endp = nullptr;
            const long long id = std::strtoll(idStr.c_str(), &endp, 10);
            if (!endp || *endp != '\0') continue;
            std::string inner;
            if (!StripNodeBody(ln.substr(eq + 3), inner)) continue;
            const auto items = SplitCommaTrim(inner);
            if (items.size() == 1 && items[0].compare(0, 4, "i32 ") == 0) {
                const std::string vStr = Trim(items[0].substr(4));
                char* vend = nullptr;
                const long long v = std::strtoll(vStr.c_str(), &vend, 10);
                if (vend && *vend == '\0') semVals[id] = v;
            }
        }
    }
    // Segunda pasada: nodos de firma; reescribe items[8]/items[9].
    std::string out;
    size_t pos = 0;
    int replaced = 0;
    const std::string target = "\"" + name + "\"";
    while (pos <= ll.size()) {
        const size_t nl = ll.find('\n', pos);
        const std::string raw = (nl == std::string::npos) ? ll.substr(pos) : ll.substr(pos, nl - pos);
        const bool hasCr = !raw.empty() && raw.back() == '\r';
        std::string content = hasCr ? raw.substr(0, raw.size() - 1) : raw;
        std::string newLine = content;
        if (!content.empty() && content[0] == '!') {
            const size_t eq = content.find(" = ", 1);
            if (eq != std::string::npos) {
                const std::string idPart = content.substr(1, eq - 1);
                std::string inner;
                if (StripNodeBody(content.substr(eq + 3), inner)) {
                    auto items = SplitCommaTrim(inner);
                    if (items.size() >= 10 && items[1] == "!" + target) {
                        bool semMatch = false;
                        if (!items[4].empty() && items[4][0] == '!') {
                            const std::string r = items[4].substr(1);
                            char* rend = nullptr;
                            const long long refId = std::strtoll(r.c_str(), &rend, 10);
                            if (rend && *rend == '\0') {
                                const auto it = semVals.find(refId);
                                semMatch = (it != semVals.end() && it->second == semIdx);
                            }
                        }
                        if (semMatch) {
                            items[8] = "i32 " + std::to_string(startRow);
                            items[9] = "i8 " + std::to_string(startCol);
                            std::string joined;
                            for (size_t i = 0; i < items.size(); ++i) {
                                if (i) joined += ", ";
                                joined += items[i];
                            }
                            newLine = "!" + idPart + " = !{" + joined + "}";
                            ++replaced;
                        }
                    }
                }
            }
        }
        if (hasCr) newLine.push_back('\r');
        out += newLine;
        if (nl == std::string::npos) break;
        out.push_back('\n');
        pos = nl + 1;
    }
    ok = (replaced == 1);
    return out;
}

bool CIEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const int ca = std::tolower(static_cast<unsigned char>(a[i]));
        const int cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb) return false;
    }
    return true;
}

const mh::dxil::ir::SigElem* FindSig(const std::vector<mh::dxil::ir::SigElem>& sig,
                                    const char* name, long long semIdx) {
    for (const auto& e : sig) {
        if (CIEquals(e.name, name) && e.sem_idx.size() == 1 && e.sem_idx[0] == semIdx) {
            return &e;
        }
    }
    return nullptr;
}

}  // namespace

int test_v01016_gpu_fallback_pso_linkage_main() {
    const char* testName = "gpu_v01016_fallback_pso_linkage_debug_layer";
    g_failures = 0;
    GpuEnv env;
    GpuEnvOptions opt;
    opt.enableDebug = true;
    opt.capture = false;
    opt.packedAttrOff = true;
    if (!SetupEnv(testName, L"link", opt, env)) return 0;

    mh::emu::SetTopoCacheEnabledOverrideForTest(0);
    mh::emu::SetBarrierFusionOverrideForTest(0);
    mh::emu::DebugResetScratchStats();

    ComPtr<ID3D12RootSignature> hostRs;
    if (!CreateSimpleRootSig(env, hostRs)) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::string derr, ierr;
    std::vector<uint8_t> msDxil, psRaw;
    bool compiled = CompileHlsl(kMsWaveFullquad, L"ms_6_5", msDxil, derr) &&
                    CompileHlsl(kPsLinkage, L"ps_6_5", psRaw, derr);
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

    // Confirmar que el MS esta bloqueado a FALLBACK por wave/barrier.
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
          "v01016 linkage: MS bloqueado por wave/barrier");

    // Disassemblar PS, forzar TEXCOORD9 en r6.w (start_row=6, start_col=3) y
    // reensamblar.
    std::string psLl;
    if (mh::dxil::dxc::Disassemble(psRaw, &psLl, &ierr) != 0 || psLl.empty()) {
        CheckS(false, std::string("disassemble PS: ") + ierr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    bool rewriteOk = false;
    const std::string psLlRewritten = ForcePsInputReg(psLl, "TEXCOORD", 9, 6, 3, rewriteOk);
    Check(rewriteOk, "v01016 linkage: rewrite exactamente un elemento TEXCOORD9");
    std::vector<uint8_t> psDxil;
    if (!rewriteOk || mh::dxil::dxc::Assemble(psLlRewritten, &psDxil, &ierr) != 0 ||
        psDxil.empty()) {
        CheckS(false, std::string("reassemble PS: ") + ierr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    std::string psCheckLl;
    if (mh::dxil::dxc::Disassemble(psDxil, &psCheckLl, &ierr) != 0 || psCheckLl.empty()) {
        CheckS(false, std::string("disassemble rewritten PS: ") + ierr);
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    std::vector<mh::dxil::ir::SigElem> psi;
    try {
        psi = mh::dxil::ir::ParsePsInputs(psCheckLl);
    } catch (const std::exception& e) {
        CheckS(false, std::string("ParsePsInputs: ") + e.what());
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    const auto* t9 = FindSig(psi, "TEXCOORD", 9);
    if (t9) {
        Check(t9->start_row == 6 && t9->start_col == 3,
              "v01016 linkage: PS TEXCOORD9 en r6.w");
    } else {
        Check(false, "v01016 linkage: TEXCOORD9 presente en PS");
    }
    struct ExpSig {
        const char* name;
        long long sem;
        long long row;
        long long col;
        long long cols;
    };
    const ExpSig exps[] = {
        {"TEXCOORD", 1, 4, 0, 3},
        {"TEXCOORD", 4, 5, 0, 4},
        {"TEXCOORD", 3, 6, 0, 3},
        {"TEXCOORD", 7, 7, 0, 2},
    };
    for (const auto& ex : exps) {
        const auto* e = FindSig(psi, ex.name, ex.sem);
        if (!e) {
            CheckS(false, std::string("v01016 linkage: ") + ex.name + std::to_string(ex.sem) +
                              " presente");
            continue;
        }
        Check(e->start_row == ex.row && e->start_col == ex.col && e->cols == ex.cols,
              "v01016 linkage: layout de entrada PS");
    }

    // Crear el mesh PSO y verificar Debug Layer limpio alrededor de la creacion
    // (sin id=660 por mismatch de firma del GfxFallback).
    env.iq->ClearStoredMessages();
    void* meshPso = CreateMeshPso(env, hostRs.Get(), msDxil, psDxil, "linkage-pso");
    const IqStats createIq = ReadIq(env.iq.Get(), "v01016_fb_pso_link/create", true);
    env.iq->ClearStoredMessages();
    Check(createIq.errors == 0 && createIq.warnings == 0,
          "v01016 linkage: PSO creation 0 errores/0 warnings");
    Check(!createIq.hasId660, "v01016 linkage: sin id=660 en creacion");
    if (!meshPso) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    ComPtr<ID3D12Resource> rt = CreateTexRt(env.dev.Get(), "link rt");
    ComPtr<ID3D12Resource> rb = CreateBuffer(env.dev.Get(), kReadbackBytes,
                                             D3D12_HEAP_TYPE_READBACK,
                                             D3D12_RESOURCE_STATE_COPY_DEST, "link rb");
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    ComPtr<ID3D12DescriptorHeap> rtvHeap =
        CreateRtvHeap(env.dev.Get(), rt.Get(), rtv, "link rtv");
    (void)rtvHeap;
    if (!rt || !rb || !rtvHeap) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }

    const mh::emu::EmuClOps cops = ClOps();
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList6> cl6;
    ComPtr<ID3D12Fence> fence;
    if (!CreateCmdObjects(env, alloc, cl6, fence, "link")) {
        ResetTestOverrides();
        TeardownEnv(env);
        return 1;
    }
    ID3D12GraphicsCommandList* gcl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
    SetupGraphics(env, gcl, hostRs.Get(), meshPso, nullptr, "link");
    ClearRtAndViewport(gcl, rtv, nullptr, false, 0.0f);
    const UINT consts[4] = {0, 0, 0, 0};
    SetGfxConsts(gcl, consts);

    const char* reason = nullptr;
    const bool emulated = mh::emu::HandleDispatchMeshReason(cl6.Get(), 1, 1, 1, cops, &reason);
    Check(emulated, "v01016 linkage: wave-blocked FALLBACK emulado");
    Check(reason && std::string(reason) == "none", "v01016 linkage: reason == none");
    Check(mh::emu::DebugScratchClamped() == 0, "v01016 linkage: scratch_clamped == 0");

    mh::emu::FlushEmuStateIfActive(gcl, cops);
    CopyRtToReadbackAt(gcl, rt.Get(), rb.Get(), 0);
    if (SubmitAndWait(env, gcl, fence.Get(), 1, "link")) {
        const uint8_t* mapped = nullptr;
        if (MapReadback(rb.Get(), kReadbackBytes, &mapped, "link")) {
            CheckAllPixels(mapped, 0, 55, 77, 99, 1, "v01016 fallback linkage");
            UnmapReadback(rb.Get());
        }
    }
    DestroyClState(cl6.Get());

    Check(mh::emu::DebugScratchClamped() == 0, "v01016 linkage: global scratch_clamped == 0");
    Check(mh::emu::DebugScratchAllocFailed() == 0,
          "v01016 linkage: global scratch_alloc_failed == 0");
    CheckIqCleanNo660(env.iq.Get(), "v01016_fallback_pso_linkage");
    const HRESULT rr = env.dev->GetDeviceRemovedReason();
    Check(SUCCEEDED(rr), "v01016 linkage: device_removed_reason == 0");

    ResetTestOverrides();
    TeardownEnv(env);
    if (g_failures == 0) {
        std::printf("%s: OK pixels=[55,77,99] emulated=1 reason=none pso_create_msgs=0 "
                    "clamped=0 infoqueue=0/0\n",
                    testName);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, g_failures);
    return 1;
}
#endif