// Pruebas unitarias Hotfix v0.10.9 (Bloque 3, paridad Rust v0.10.9):
//  - diferimiento por etapa en los 12 Set*Root*, Set*RootSignature y
//    SetPipelineState; restore en comandos no diferidos
//  - flags por etapa (ClStageEmuFlags), aislamiento PrepareNew*
//  - cache EmuClOps TLS con epoch multihilo; cache TLS de ClState con generacion
//  - cache EmuPso por CL con generacion global; seleccion de variante cacheada
//  - delta-binding de root args (mismo arg 0 llamadas, cambio 1, RS full rebind)
//  - microbenchmark CPU 4 hilos / 4 CLs x 5000 draws (--cpu-microbench)
#include <windows.h>
#define CINTERFACE
#include <d3d12.h>
#undef CINTERFACE

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/track.h"

namespace mh::proxy_test {
void HookCommandList(void* obj);
void HookClExecuteIndirectSlotForTest(void* obj);
mh::emu::EmuClOps GetClOpsForTest(void* cl);
void InvalidateClOpsForTest(void* cl);
uint64_t ClOpsEpochForTest();
uint64_t ClOpsTlsHitsForTest();
uint64_t ClOpsTlsMissesForTest();
void ResetClOpsTlsCountersForTest();
}  // namespace mh::proxy_test

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0109_block3: %s\n", what);
        ++g_failures;
    }
}

// ---------------------------------------------------------------------------
// Fake command list + grabadores de llamadas al driver
// ---------------------------------------------------------------------------
struct RecStats {
    void Reset() { *this = RecStats{}; }
    int psoCalls = 0;
    uint64_t psoLast = 0;
    int cmpRsCalls = 0;
    uint64_t cmpRsLast = 0;
    int gfxRsCalls = 0;
    uint64_t gfxRsLast = 0;
    int ibCalls = 0;
    uint64_t ibLast = 0;
    int topoCalls = 0;
    uint32_t topoLast = 0;
    int vbCalls = 0;
    int descHeapsCalls = 0;
    int dispatchCalls = 0;
    int drawInstCalls = 0;
    int drawIdxCalls = 0;
    int closeCalls = 0;
    int execIndirectCalls = 0;
    int barrier7Calls = 0;
    int resBarrierCalls = 0;
    int dispatchMeshCalls = 0;
    int rootFwdTotal = 0;
    int rootFwdLastSlot = -1;
    uint32_t rootFwdLastIdx = 0;
    uint64_t rootFwdLastVal = 0;
};
RecStats g_st;

void STDMETHODCALLTYPE RecSetPso(ID3D12GraphicsCommandList*, ID3D12PipelineState* pso) {
    ++g_st.psoCalls;
    g_st.psoLast = reinterpret_cast<uintptr_t>(pso);
}
void STDMETHODCALLTYPE RecSetCmpRs(ID3D12GraphicsCommandList*, ID3D12RootSignature* rs) {
    ++g_st.cmpRsCalls;
    g_st.cmpRsLast = reinterpret_cast<uintptr_t>(rs);
}
void STDMETHODCALLTYPE RecSetGfxRs(ID3D12GraphicsCommandList*, ID3D12RootSignature* rs) {
    ++g_st.gfxRsCalls;
    g_st.gfxRsLast = reinterpret_cast<uintptr_t>(rs);
}
void STDMETHODCALLTYPE RecSetIb(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW* view) {
    ++g_st.ibCalls;
    g_st.ibLast = view ? static_cast<uint64_t>(view->BufferLocation) : 0ull;
}
void STDMETHODCALLTYPE RecSetTopo(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY topo) {
    ++g_st.topoCalls;
    g_st.topoLast = static_cast<uint32_t>(topo);
}
void STDMETHODCALLTYPE RecSetVb(ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*) {
    ++g_st.vbCalls;
}
void STDMETHODCALLTYPE RecDescHeaps(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*) {
    ++g_st.descHeapsCalls;
}
void STDMETHODCALLTYPE RecDispatch(ID3D12GraphicsCommandList*, UINT, UINT, UINT) { ++g_st.dispatchCalls; }
void STDMETHODCALLTYPE RecDrawInst(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT) { ++g_st.drawInstCalls; }
void STDMETHODCALLTYPE RecDrawIdx(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT) { ++g_st.drawIdxCalls; }
HRESULT STDMETHODCALLTYPE RecClose(ID3D12GraphicsCommandList*) {
    ++g_st.closeCalls;
    return S_OK;
}
void STDMETHODCALLTYPE RecExecIndirect(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*,
                                       UINT64, ID3D12Resource*, UINT64) {
    ++g_st.execIndirectCalls;
}
void STDMETHODCALLTYPE RecBarrier7(ID3D12GraphicsCommandList7*, UINT, const D3D12_BARRIER_GROUP*) {
    ++g_st.barrier7Calls;
}
void STDMETHODCALLTYPE RecResourceBarrier(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*) {
    ++g_st.resBarrierCalls;
}
void STDMETHODCALLTYPE RecDispatchMeshOrig(ID3D12GraphicsCommandList6*, UINT, UINT, UINT) {
    ++g_st.dispatchMeshCalls;
}
void STDMETHODCALLTYPE RecRootTable0(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 0;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = h.ptr;
}
void STDMETHODCALLTYPE RecRootTable1(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 1;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = h.ptr;
}
void STDMETHODCALLTYPE RecRootC1_2(ID3D12GraphicsCommandList*, UINT idx, UINT src, UINT) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 2;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = src;
}
void STDMETHODCALLTYPE RecRootC1_3(ID3D12GraphicsCommandList*, UINT idx, UINT src, UINT) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 3;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = src;
}
void STDMETHODCALLTYPE RecRootCN4(ID3D12GraphicsCommandList*, UINT idx, UINT num, const void* src, UINT) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 4;
    g_st.rootFwdLastIdx = idx;
    uint32_t first = 0;
    if (src && num > 0) std::memcpy(&first, src, sizeof(first));
    g_st.rootFwdLastVal = first;
}
void STDMETHODCALLTYPE RecRootCN5(ID3D12GraphicsCommandList*, UINT idx, UINT num, const void* src, UINT) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 5;
    g_st.rootFwdLastIdx = idx;
    uint32_t first = 0;
    if (src && num > 0) std::memcpy(&first, src, sizeof(first));
    g_st.rootFwdLastVal = first;
}
void STDMETHODCALLTYPE RecRootVa6(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 6;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
}
void STDMETHODCALLTYPE RecRootVa7(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 7;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
}
void STDMETHODCALLTYPE RecRootVa8(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 8;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
}
void STDMETHODCALLTYPE RecRootVa9(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 9;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
}
void STDMETHODCALLTYPE RecRootVa10(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 10;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
}
void STDMETHODCALLTYPE RecRootVa11(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 11;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
}

int FakeUnusedSlot() { return 0; }

struct Vt81 {
    void* s[81];
};

struct FakeClObj {
    void** vtbl = nullptr;
};

HRESULT STDMETHODCALLTYPE FakeClQi(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    const GUID& g = riid;
    if (std::memcmp(&g, &IID_ID3D12GraphicsCommandList, sizeof(GUID)) == 0 ||
        std::memcmp(&g, &IID_ID3D12GraphicsCommandList4, sizeof(GUID)) == 0 ||
        std::memcmp(&g, &IID_ID3D12GraphicsCommandList6, sizeof(GUID)) == 0 ||
        std::memcmp(&g, &IID_ID3D12GraphicsCommandList7, sizeof(GUID)) == 0) {
        *ppv = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE FakeClAddRef(IUnknown*) { return 2; }
ULONG STDMETHODCALLTYPE FakeClRelease(IUnknown*) { return 1; }
D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE FakeClGetType(void*) { return D3D12_COMMAND_LIST_TYPE_DIRECT; }

FakeClObj* MakeHookedFakeCl(Vt81** outVt) {
    auto* vt = new Vt81();
    for (void*& p : vt->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt->s[0] = reinterpret_cast<void*>(&FakeClQi);
    vt->s[1] = reinterpret_cast<void*>(&FakeClAddRef);
    vt->s[2] = reinterpret_cast<void*>(&FakeClRelease);
    vt->s[8] = reinterpret_cast<void*>(&FakeClGetType);
    vt->s[9] = reinterpret_cast<void*>(&RecClose);
    vt->s[12] = reinterpret_cast<void*>(&RecDrawInst);
    vt->s[13] = reinterpret_cast<void*>(&RecDrawIdx);
    vt->s[14] = reinterpret_cast<void*>(&RecDispatch);
    vt->s[20] = reinterpret_cast<void*>(&RecSetTopo);
    vt->s[25] = reinterpret_cast<void*>(&RecSetPso);
    vt->s[26] = reinterpret_cast<void*>(&RecResourceBarrier);
    vt->s[28] = reinterpret_cast<void*>(&RecDescHeaps);
    vt->s[29] = reinterpret_cast<void*>(&RecSetCmpRs);
    vt->s[30] = reinterpret_cast<void*>(&RecSetGfxRs);
    vt->s[31] = reinterpret_cast<void*>(&RecRootTable0);
    vt->s[32] = reinterpret_cast<void*>(&RecRootTable1);
    vt->s[33] = reinterpret_cast<void*>(&RecRootC1_2);
    vt->s[34] = reinterpret_cast<void*>(&RecRootC1_3);
    vt->s[35] = reinterpret_cast<void*>(&RecRootCN4);
    vt->s[36] = reinterpret_cast<void*>(&RecRootCN5);
    vt->s[37] = reinterpret_cast<void*>(&RecRootVa6);
    vt->s[38] = reinterpret_cast<void*>(&RecRootVa7);
    vt->s[39] = reinterpret_cast<void*>(&RecRootVa8);
    vt->s[40] = reinterpret_cast<void*>(&RecRootVa9);
    vt->s[41] = reinterpret_cast<void*>(&RecRootVa10);
    vt->s[42] = reinterpret_cast<void*>(&RecRootVa11);
    vt->s[43] = reinterpret_cast<void*>(&RecSetIb);
    vt->s[44] = reinterpret_cast<void*>(&RecSetVb);
    vt->s[59] = reinterpret_cast<void*>(&RecExecIndirect);
    vt->s[79] = reinterpret_cast<void*>(&RecDispatchMeshOrig);
    vt->s[80] = reinterpret_cast<void*>(&RecBarrier7);
    auto* obj = new FakeClObj();
    obj->vtbl = vt->s;
    mh::proxy_test::HookCommandList(obj);
    if (outVt) *outVt = vt;
    return obj;
}

void CleanupFakeCl(void* cl) {
    if (auto s = mh::track::FindClState(cl)) {
        try {
            s->emuDirtyReset();
        } catch (...) {
        }
    }
    mh::emu::OnClDestroyed(cl);
    mh::track::OnCmdDestroyed(cl);
    mh::proxy_test::InvalidateClOpsForTest(cl);
}

void SeedHostState(void* cl, bool gfxDirty, bool cmpDirty) {
    mh::track::OnCmdReset(cl, nullptr);
    auto s = mh::track::GetClState(cl);
    s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000));
    s->gfx.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x3000));
    s->cmp.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x2000));
    s->topo = 4;
    s->hasIb = true;
    s->ib.BufferLocation = 0x5000;
    s->ib.SizeInBytes = 60;
    s->ib.Format = static_cast<DXGI_FORMAT>(0);
    s->graphics_state_dirty = gfxDirty;
    s->compute_state_dirty = cmpDirty;
    if (gfxDirty || cmpDirty) mh::track::SetEmuActive(*s, true);
}

void SetStageDirty(void* cl, bool gfx, bool cmp) {
    auto s = mh::track::GetClState(cl);
    s->graphics_state_dirty = gfx;
    s->compute_state_dirty = cmp;
    if (gfx || cmp)
        mh::track::SetEmuActive(*s, true);
    else if (s->emuActive)
        mh::track::SetEmuActive(*s, false);
}

ID3D12GraphicsCommandList* ClPtr(void* p) { return static_cast<ID3D12GraphicsCommandList*>(p); }

// ---------------------------------------------------------------------------
// 1. Flags por etapa (cl_stage_emu_flags)
// ---------------------------------------------------------------------------
void TestStageFlags() {
    using namespace mh::track;
    const StageEmuFlags nullFlags = ClStageEmuFlags(nullptr);
    Check(!nullFlags.graphics && !nullFlags.compute, "stage flags: null => (false,false)");
    Check(!ClEmuGraphicsActive(nullptr) && !ClEmuComputeActive(nullptr), "stage flags: null helpers false");

    const uintptr_t base = 0xFEED3001ull;
    void* cl = reinterpret_cast<void*>(base);
    OnCmdDestroyed(cl);
    OnCmdReset(cl, nullptr);
    SetStageDirty(cl, true, false);
    auto f = ClStageEmuFlags(cl);
    Check(f.graphics && !f.compute, "stage flags: solo graphics");
    Check(ClEmuGraphicsActive(cl) && !ClEmuComputeActive(cl), "stage flags: helpers graphics only");
    SetStageDirty(cl, false, true);
    f = ClStageEmuFlags(cl);
    Check(!f.graphics && f.compute, "stage flags: solo compute");
    SetStageDirty(cl, true, true);
    f = ClStageEmuFlags(cl);
    Check(f.graphics && f.compute, "stage flags: ambos");
    SetStageDirty(cl, false, false);
    f = ClStageEmuFlags(cl);
    Check(!f.graphics && !f.compute, "stage flags: limpios");
    OnCmdDestroyed(cl);
}

// ---------------------------------------------------------------------------
// 2. Matriz de diferimiento de los 12 Set*Root*
// ---------------------------------------------------------------------------
struct RootCase {
    int slot;
    bool graphics;
    UINT idx;
    int kind;  // 0 table, 1 c1, 2 cn, 3 cbv, 4 srv, 5 uav
    uint64_t val;
};

void InvokeRootCase(Vt81* vt, ID3D12GraphicsCommandList* clp, const RootCase& c, const UINT consts[2]) {
    if (c.kind == 0) {
        using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
        reinterpret_cast<Fn>(vt->s[c.slot])(clp, c.idx, D3D12_GPU_DESCRIPTOR_HANDLE{c.val});
    } else if (c.kind == 1) {
        using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
        reinterpret_cast<Fn>(vt->s[c.slot])(clp, c.idx, static_cast<UINT>(c.val), 0);
    } else if (c.kind == 2) {
        using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
        reinterpret_cast<Fn>(vt->s[c.slot])(clp, c.idx, 2, consts, 0);
    } else {
        using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
        reinterpret_cast<Fn>(vt->s[c.slot])(clp, c.idx, c.val);
    }
}

void TestDeferralMatrix() {
    const std::vector<RootCase> cases = {
        {31, false, 10, 0, 0x11}, {32, true, 11, 0, 0x22}, {33, false, 12, 1, 0x55},
        {34, true, 13, 1, 0x55},  {35, false, 14, 2, 0x1111}, {36, true, 15, 2, 0x1111},
        {37, false, 16, 3, 0x77}, {38, true, 17, 3, 0x77}, {39, false, 18, 4, 0x88},
        {40, true, 19, 4, 0x88},  {41, false, 20, 5, 0x99}, {42, true, 21, 5, 0x99},
    };
    const UINT consts[2] = {0x1111u, 0x2222u};
    Vt81* vt = nullptr;
    FakeClObj* obj = MakeHookedFakeCl(&vt);
    void* cl = obj;
    auto* clp = reinterpret_cast<ID3D12GraphicsCommandList*>(obj);
    SeedHostState(cl, false, false);

    // graphics activo, compute inactivo
    for (const RootCase& c : cases) {
        SetStageDirty(cl, true, false);
        g_st.Reset();
        InvokeRootCase(vt, clp, c, consts);
        if (c.graphics) {
            Check(g_st.psoCalls == 0 && g_st.cmpRsCalls == 0 && g_st.gfxRsCalls == 0 && g_st.ibCalls == 0 &&
                      g_st.topoCalls == 0 && g_st.rootFwdTotal == 0,
                  "defer matrix: graphics activo difiere setter graphics (0 llamadas driver)");
        } else {
            Check(g_st.rootFwdTotal == 1 && g_st.rootFwdLastSlot == (c.slot - 31) &&
                      g_st.rootFwdLastIdx == c.idx && g_st.rootFwdLastVal == c.val,
                  "defer matrix: compute inactivo reenvia setter compute");
            Check(g_st.psoCalls == 0 && g_st.cmpRsCalls == 0 && g_st.gfxRsCalls == 0 && g_st.ibCalls == 0 &&
                      g_st.topoCalls == 0,
                  "defer matrix: compute inactivo no restaura nada");
        }
        auto s = mh::track::GetClState(cl);
        const auto& bs = c.graphics ? s->gfx : s->cmp;
        Check(c.idx < bs.args.size(), "defer matrix: arg trackeado");
        Check(s->graphics_state_dirty && !s->compute_state_dirty && s->emuActive,
              "defer matrix: flags graphics-only preservados");
    }

    // compute activo, graphics inactivo
    for (const RootCase& c : cases) {
        SetStageDirty(cl, false, true);
        g_st.Reset();
        InvokeRootCase(vt, clp, c, consts);
        if (!c.graphics) {
            Check(g_st.rootFwdTotal == 0 && g_st.psoCalls == 0 && g_st.cmpRsCalls == 0 &&
                      g_st.gfxRsCalls == 0 && g_st.ibCalls == 0 && g_st.topoCalls == 0,
                  "defer matrix: compute activo difiere setter compute (0 llamadas driver)");
        } else {
            Check(g_st.rootFwdTotal == 1 && g_st.rootFwdLastSlot == (c.slot - 31) &&
                      g_st.rootFwdLastIdx == c.idx && g_st.rootFwdLastVal == c.val,
                  "defer matrix: graphics inactivo reenvia setter graphics");
            Check(g_st.psoCalls == 0 && g_st.cmpRsCalls == 0 && g_st.gfxRsCalls == 0 && g_st.ibCalls == 0 &&
                      g_st.topoCalls == 0,
                  "defer matrix: graphics inactivo no restaura nada");
        }
        auto s = mh::track::GetClState(cl);
        Check(!s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "defer matrix: flags compute-only preservados");
    }

    // ambos activos: todos diferidos
    for (const RootCase& c : cases) {
        SetStageDirty(cl, true, true);
        g_st.Reset();
        InvokeRootCase(vt, clp, c, consts);
        Check(g_st.rootFwdTotal == 0 && g_st.psoCalls == 0 && g_st.cmpRsCalls == 0 && g_st.gfxRsCalls == 0 &&
                  g_st.ibCalls == 0 && g_st.topoCalls == 0,
              "defer matrix: ambos activos difieren los 12 setters");
    }

    // ambos inactivos: todos forward, sin restore
    for (const RootCase& c : cases) {
        SetStageDirty(cl, false, false);
        g_st.Reset();
        InvokeRootCase(vt, clp, c, consts);
        Check(g_st.rootFwdTotal == 1 && g_st.rootFwdLastSlot == (c.slot - 31) &&
                  g_st.rootFwdLastIdx == c.idx && g_st.rootFwdLastVal == c.val,
              "defer matrix: ambos inactivos reenvian setter");
        Check(g_st.psoCalls == 0 && g_st.cmpRsCalls == 0 && g_st.gfxRsCalls == 0 && g_st.ibCalls == 0 &&
                  g_st.topoCalls == 0,
              "defer matrix: ambos inactivos no restauran");
    }

    CleanupFakeCl(cl);
    Check(!mh::track::AnyEmuActive(), "defer matrix: sin fuga AnyEmuActive");
}

// ---------------------------------------------------------------------------
// 3. Set*RootSignature y SetPipelineState
// ---------------------------------------------------------------------------
void TestRootSignatureAndPipelineState() {
    Vt81* vt = nullptr;
    FakeClObj* obj = MakeHookedFakeCl(&vt);
    void* cl = obj;
    auto* clp = reinterpret_cast<ID3D12GraphicsCommandList*>(obj);
    using FnRs = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
    using FnSetPso = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);

    // graphics dirty only: SetGraphicsRootSignature prepara graphics; compute intacto.
    SeedHostState(cl, true, false);
    g_st.Reset();
    reinterpret_cast<FnRs>(vt->s[30])(clp, reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(0x3100)));
    Check(g_st.psoCalls == 1 && g_st.gfxRsCalls == 1 && g_st.gfxRsLast == 0x3100 && g_st.ibCalls == 1 &&
              g_st.topoCalls == 1 && g_st.cmpRsCalls == 0 && g_st.rootFwdTotal == 0,
          "RS hooks: graphics dirty prepara solo graphics (PSO+IB+topo, sin replay args)");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->graphics_state_dirty && !s->compute_state_dirty && !s->emuActive,
              "RS hooks: graphics dirty limpia graphics y baja emuActive");
    }

    // compute dirty only: SetComputeRootSignature prepara compute; graphics intacto.
    SeedHostState(cl, false, true);
    g_st.Reset();
    reinterpret_cast<FnRs>(vt->s[29])(clp, reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(0x2100)));
    Check(g_st.psoCalls == 1 && g_st.cmpRsCalls == 1 && g_st.cmpRsLast == 0x2100 && g_st.gfxRsCalls == 0 &&
              g_st.ibCalls == 0 && g_st.topoCalls == 0 && g_st.rootFwdTotal == 0,
          "RS hooks: compute dirty prepara solo compute (PSO, sin replay args)");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->graphics_state_dirty && !s->compute_state_dirty && !s->emuActive,
              "RS hooks: compute dirty limpia ambos/baja emuActive");
    }

    // solo compute dirty: SetGraphicsRootSignature no prepara graphics.
    SeedHostState(cl, false, true);
    g_st.Reset();
    reinterpret_cast<FnRs>(vt->s[30])(clp, reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(0x3200)));
    Check(g_st.psoCalls == 0 && g_st.gfxRsCalls == 1 && g_st.gfxRsLast == 0x3200 && g_st.ibCalls == 0 &&
              g_st.topoCalls == 0 && g_st.cmpRsCalls == 0,
          "RS hooks: graphics inactivo solo reenvia su RS");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "RS hooks: compute dirty preservado");
    }

    // solo graphics dirty: SetComputeRootSignature no prepara compute.
    SeedHostState(cl, true, false);
    g_st.Reset();
    reinterpret_cast<FnRs>(vt->s[29])(clp, reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(0x2200)));
    Check(g_st.psoCalls == 0 && g_st.cmpRsCalls == 1 && g_st.cmpRsLast == 0x2200 && g_st.gfxRsCalls == 0 &&
              g_st.ibCalls == 0 && g_st.topoCalls == 0,
          "RS hooks: compute inactivo solo reenvia su RS");
    {
        auto s = mh::track::GetClState(cl);
        Check(s->graphics_state_dirty && !s->compute_state_dirty && s->emuActive,
              "RS hooks: graphics dirty preservado");
    }

    // SetPipelineState emulado: no restaura ni reenvia, solo trackea.
    void* emuPsoKey = reinterpret_cast<void*>(static_cast<uintptr_t>(0xE001));
    Check(mh::emu::RegisterDummyEmuPsoForTest(emuPsoKey, 0x1234ull) != nullptr, "pso: registrar dummy emu");
    SeedHostState(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnSetPso>(vt->s[25])(clp, static_cast<ID3D12PipelineState*>(emuPsoKey));
    Check(g_st.psoCalls == 0 && g_st.cmpRsCalls == 0 && g_st.gfxRsCalls == 0 && g_st.ibCalls == 0 &&
              g_st.topoCalls == 0,
          "SetPipelineState emu: no restaura ni reenvia");
    {
        auto s = mh::track::GetClState(cl);
        Check(s->pso == emuPsoKey && s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "SetPipelineState emu: trackea PSO y conserva flags");
    }
    // SetPipelineState no emulado: restaura ambas etapas y reenvia nuevo PSO.
    SeedHostState(cl, true, true);
    SetStageDirty(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnSetPso>(vt->s[25])(clp, reinterpret_cast<ID3D12PipelineState*>(static_cast<uintptr_t>(0x7777)));
    Check(g_st.cmpRsCalls == 1 && g_st.gfxRsCalls == 1 && g_st.ibCalls == 1 && g_st.topoCalls == 1,
          "SetPipelineState no-emu: restaura ambas etapas");
    Check(g_st.psoCalls == 3 && g_st.psoLast == 0x7777,
          "SetPipelineState no-emu: 2 restores PSO + forward nuevo PSO");
    {
        auto s = mh::track::GetClState(cl);
        Check(s->pso == reinterpret_cast<void*>(static_cast<uintptr_t>(0x7777)) && !s->graphics_state_dirty &&
                  !s->compute_state_dirty && !s->emuActive,
              "SetPipelineState no-emu: trackea y limpia flags");
    }
    mh::emu::UnregisterEmuPsoForTest(emuPsoKey);
    CleanupFakeCl(cl);
    Check(!mh::track::AnyEmuActive(), "RS/PSO hooks: sin fuga AnyEmuActive");
}

// ---------------------------------------------------------------------------
// 4. Comandos no diferidos restauran antes de reutilizar el estado host
// ---------------------------------------------------------------------------
void TestNonDeferredCommandsRestore() {
    Vt81* vt = nullptr;
    FakeClObj* obj = MakeHookedFakeCl(&vt);
    void* cl = obj;
    auto* clp = reinterpret_cast<ID3D12GraphicsCommandList*>(obj);
    using FnDispatch = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
    using FnDrawIdx = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
    using FnDrawInst = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
    using FnDesc = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
    using FnClose = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
    using FnExec = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                           ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
    using FnTopo = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY);
    using FnIb = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*);
    using FnVb = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT,
                                          const D3D12_VERTEX_BUFFER_VIEW*);
    using FnBarrier7 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT, const D3D12_BARRIER_GROUP*);
    using FnResBar = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);

    auto expectRestored = [&](const char* label) {
        auto s = mh::track::FindClState(cl);
        Check(s && !s->graphics_state_dirty && !s->compute_state_dirty && !s->emuActive, label);
    };

    SeedHostState(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnDispatch>(vt->s[14])(clp, 1, 2, 3);
    Check(g_st.dispatchCalls == 1 && g_st.psoCalls == 1 && g_st.cmpRsCalls == 1 && g_st.gfxRsCalls == 1 &&
              g_st.ibCalls == 1 && g_st.topoCalls == 1,
          "restore: Dispatch restaura ambas etapas antes de reenviar");
    expectRestored("restore: Dispatch limpia flags");

    SeedHostState(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnDrawIdx>(vt->s[13])(clp, 3, 1, 0, 0, 0);
    Check(g_st.drawIdxCalls == 1 && g_st.psoCalls == 1, "restore: DrawIndexed restaura ambas");
    expectRestored("restore: DrawIndexed limpia flags");

    SeedHostState(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnDrawInst>(vt->s[12])(clp, 3, 1, 0, 0);
    Check(g_st.drawInstCalls == 1 && g_st.psoCalls == 1, "restore: DrawInstanced restaura ambas");
    expectRestored("restore: DrawInstanced limpia flags");

    SeedHostState(cl, true, true);
    g_st.Reset();
    int dummySig = 0;
    reinterpret_cast<FnExec>(vt->s[59])(clp, reinterpret_cast<ID3D12CommandSignature*>(&dummySig), 1, nullptr, 0,
                                       nullptr, 0);
    Check(g_st.execIndirectCalls == 1 && g_st.psoCalls == 1, "restore: ExecuteIndirect no-mesh restaura ambas");
    expectRestored("restore: ExecuteIndirect no-mesh limpia flags");

    SeedHostState(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnDesc>(vt->s[28])(clp, 0, nullptr);
    Check(g_st.descHeapsCalls == 1 && g_st.psoCalls == 2, "restore: SetDescriptorHeaps restaura ambas");
    expectRestored("restore: SetDescriptorHeaps limpia flags");

    // Enhanced Barrier: FlushEmuStateIfActive restaura ambas y reenvia.
    SeedHostState(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnBarrier7>(vt->s[80])(reinterpret_cast<ID3D12GraphicsCommandList7*>(obj), 0, nullptr);
    Check(g_st.barrier7Calls == 1 && g_st.psoCalls == 1,
          "restore: Enhanced Barrier restaura ambas antes de reenviar");
    expectRestored("restore: Enhanced Barrier limpia flags");

    // ResourceBarrier legacy: paridad Rust (no restaura; solo flush pending).
    SeedHostState(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnResBar>(vt->s[26])(clp, 0, nullptr);
    Check(g_st.resBarrierCalls == 1, "restore: ResourceBarrier legacy reenvia original");
    {
        auto s = mh::track::FindClState(cl);
        Check(s && s->graphics_state_dirty && s->compute_state_dirty,
              "restore: ResourceBarrier legacy no altera flags (paridad Rust)");
    }

    // IA/topologia: restauran solo graphics.
    SeedHostState(cl, true, true);
    g_st.Reset();
    reinterpret_cast<FnTopo>(vt->s[20])(clp, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(5));
    Check(g_st.topoCalls == 2 && g_st.topoLast == 5 && g_st.gfxRsCalls == 1 && g_st.ibCalls == 1 &&
              g_st.cmpRsCalls == 0,
          "restore: IASetPrimitiveTopology restaura solo graphics");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "restore: topologia conserva compute dirty");
    }
    SeedHostState(cl, true, true);
    g_st.Reset();
    D3D12_INDEX_BUFFER_VIEW ib{};
    ib.BufferLocation = 0x6000;
    ib.SizeInBytes = 36;
    reinterpret_cast<FnIb>(vt->s[43])(clp, &ib);
    Check(g_st.ibCalls == 2 && g_st.ibLast == 0x6000 && g_st.cmpRsCalls == 0,
          "restore: IASetIndexBuffer restaura solo graphics");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "restore: index buffer conserva compute dirty");
    }
    SeedHostState(cl, true, true);
    g_st.Reset();
    D3D12_VERTEX_BUFFER_VIEW vb{};
    vb.BufferLocation = 0x7000;
    vb.SizeInBytes = 24;
    vb.StrideInBytes = 12;
    reinterpret_cast<FnVb>(vt->s[44])(clp, 0, 1, &vb);
    Check(g_st.vbCalls == 1 && g_st.cmpRsCalls == 0, "restore: IASetVertexBuffers restaura solo graphics");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "restore: vertex buffers conserva compute dirty");
    }

    // Close: restaura ambas y resetea tracking.
    SeedHostState(cl, true, true);
    g_st.Reset();
    const HRESULT hr = reinterpret_cast<FnClose>(vt->s[9])(clp);
    Check(hr == S_OK && g_st.closeCalls == 1 && g_st.psoCalls == 2 && g_st.cmpRsCalls == 1 &&
              g_st.gfxRsCalls == 1 && g_st.ibCalls == 1 && g_st.topoCalls == 1,
          "restore: Close restaura ambas antes de cerrar");
    {
        auto s = mh::track::FindClState(cl);
        Check(s && !s->graphics_state_dirty && !s->compute_state_dirty && !s->emuActive &&
                  s->gfx.rs == nullptr && s->cmp.rs == nullptr && s->pso == nullptr,
              "restore: Close deja tracking reset");
    }

    CleanupFakeCl(cl);
    Check(!mh::track::AnyEmuActive(), "restore commands: sin fuga AnyEmuActive");
}

// ---------------------------------------------------------------------------
// 5. Aislamiento de PrepareNew*
// ---------------------------------------------------------------------------
void TestPrepareNewIsolation() {
    using namespace mh::track;
    const uintptr_t base = 0xFEED3002ull;
    void* cl = reinterpret_cast<void*>(base);
    OnCmdDestroyed(cl);
    OnCmdReset(cl, nullptr);
    auto s = GetClState(cl);
    s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0xABCD));
    s->gfx.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x4321));
    s->cmp.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
    s->topo = 4;
    s->hasIb = true;
    s->ib.BufferLocation = 0x9999;
    s->ib.SizeInBytes = 12;

    struct Local {
        static void STDMETHODCALLTYPE pso(ID3D12GraphicsCommandList*, ID3D12PipelineState*) { ++g_st.psoCalls; }
        static void STDMETHODCALLTYPE ib(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*) {
            ++g_st.ibCalls;
        }
        static void STDMETHODCALLTYPE topo(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY) {
            ++g_st.topoCalls;
        }
    };
    mh::emu::EmuClOps ops;
    ops.setPipelineState = &Local::pso;
    ops.iasetIndexBuffer = &Local::ib;
    ops.iasetPrimitiveTopology = &Local::topo;

    s->graphics_state_dirty = false;
    s->compute_state_dirty = true;
    SetEmuActive(*s, true);
    g_st.Reset();
    mh::emu::PrepareNewGraphicsRootSignature(ClPtr(cl), ops);
    Check(g_st.psoCalls == 0 && g_st.ibCalls == 0 && g_st.topoCalls == 0,
          "prepare isolation: PrepareNewGraphics no-op con compute-only dirty");
    Check(s->compute_state_dirty && s->emuActive, "prepare isolation: compute dirty intacto");

    s->graphics_state_dirty = true;
    s->compute_state_dirty = false;
    g_st.Reset();
    mh::emu::PrepareNewComputeRootSignature(ClPtr(cl), ops);
    Check(g_st.psoCalls == 0 && g_st.ibCalls == 0 && g_st.topoCalls == 0,
          "prepare isolation: PrepareNewCompute no-op con graphics-only dirty");
    Check(s->graphics_state_dirty && s->emuActive, "prepare isolation: graphics dirty intacto");

    s->graphics_state_dirty = true;
    s->compute_state_dirty = true;
    SetEmuActive(*s, true);
    g_st.Reset();
    mh::emu::PrepareNewComputeRootSignature(ClPtr(cl), ops);
    Check(g_st.psoCalls == 1 && g_st.ibCalls == 0 && g_st.topoCalls == 0 && !s->compute_state_dirty &&
              s->graphics_state_dirty && s->emuActive,
          "prepare isolation: PrepareNewCompute solo prepara compute");
    g_st.Reset();
    mh::emu::PrepareNewGraphicsRootSignature(ClPtr(cl), ops);
    Check(g_st.psoCalls == 1 && g_st.ibCalls == 1 && g_st.topoCalls == 1 && !s->graphics_state_dirty &&
              !s->emuActive,
          "prepare isolation: PrepareNewGraphics prepara graphics y baja emuActive");

    s->graphics_state_dirty = true;
    s->compute_state_dirty = false;
    SetEmuActive(*s, true);
    mh::emu::EmuClOps incomplete = ops;
    incomplete.iasetPrimitiveTopology = nullptr;
    g_st.Reset();
    mh::emu::PrepareNewGraphicsRootSignature(ClPtr(cl), incomplete);
    Check(g_st.psoCalls == 0 && s->graphics_state_dirty, "prepare isolation: op ausente conserva dirty");
    s->emuDirtyReset();
    OnCmdDestroyed(cl);
    Check(!AnyEmuActive(), "prepare isolation: sin fuga AnyEmuActive");
}

// ---------------------------------------------------------------------------
// 6. Cache EmuClOps TLS + epoch multihilo
// ---------------------------------------------------------------------------
int g_execACalls = 0;
int g_execBCalls = 0;
void STDMETHODCALLTYPE FakeExecA(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64,
                                ID3D12Resource*, UINT64) {
    ++g_execACalls;
}
void STDMETHODCALLTYPE FakeExecB(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64,
                                ID3D12Resource*, UINT64) {
    g_execBCalls += 2;
}

void TestOpsCacheTlsEpoch() {
    using namespace mh::proxy_test;
    Vt81* vt = new Vt81();
    for (void*& p : vt->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt->s[0] = reinterpret_cast<void*>(&FakeClQi);
    vt->s[1] = reinterpret_cast<void*>(&FakeClAddRef);
    vt->s[2] = reinterpret_cast<void*>(&FakeClRelease);
    vt->s[8] = reinterpret_cast<void*>(&FakeClGetType);
    vt->s[59] = reinterpret_cast<void*>(&FakeExecA);
    auto* obj = new FakeClObj();
    obj->vtbl = vt->s;
    HookCommandList(obj);

    ResetClOpsTlsCountersForTest();
    const uint64_t epoch0 = ClOpsEpochForTest();
    const mh::emu::EmuClOps ops1 = GetClOpsForTest(obj);
    Check(ops1.executeIndirect == &FakeExecA, "ops cache: resuelve original A");
    const uint64_t misses1 = ClOpsTlsMissesForTest();
    const uint64_t hits1 = ClOpsTlsHitsForTest();
    const mh::emu::EmuClOps ops2 = GetClOpsForTest(obj);
    Check(ops2.executeIndirect == &FakeExecA, "ops cache: segundo lookup igual");
    Check(ClOpsTlsHitsForTest() == hits1 + 1, "ops cache: segundo lookup hit TLS sin lock");
    Check(ClOpsTlsMissesForTest() == misses1, "ops cache: hit TLS no incrementa misses");

    std::atomic<int> mismatches{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 256; ++i) {
                const mh::emu::EmuClOps o = GetClOpsForTest(obj);
                if (o.executeIndirect != &FakeExecA) ++mismatches;
            }
        });
    }
    for (auto& th : threads) th.join();
    Check(mismatches.load() == 0, "ops cache: 4 hilos ven A (sin carreras)");

    vt->s[59] = reinterpret_cast<void*>(&FakeExecB);
    HookClExecuteIndirectSlotForTest(obj);
    const uint64_t epochBefore = ClOpsEpochForTest();
    InvalidateClOpsForTest(obj);
    Check(ClOpsEpochForTest() == epochBefore + 1, "ops cache: InvalidateClOps incrementa epoch");
    const mh::emu::EmuClOps opsB = GetClOpsForTest(obj);
    Check(opsB.executeIndirect == &FakeExecB, "ops cache: tras epoch devuelve original B");

    std::atomic<int> mismatchesB{0};
    threads.clear();
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 128; ++i) {
                const mh::emu::EmuClOps o = GetClOpsForTest(obj);
                if (o.executeIndirect != &FakeExecB) ++mismatchesB;
            }
        });
    }
    for (auto& th : threads) th.join();
    Check(mismatchesB.load() == 0, "ops cache: 4 hilos ven B tras invalidacion");

    Vt81* vt2 = new Vt81();
    for (void*& p : vt2->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt2->s[59] = reinterpret_cast<void*>(&FakeExecA);
    obj->vtbl = vt2->s;
    {
        const mh::emu::EmuClOps opsVt2 = GetClOpsForTest(obj);
        Check(opsVt2.executeIndirect == &FakeExecA, "ops cache: vtable distinta no reutiliza B");
    }
    (void)epoch0;
    (void)g_execACalls;
    (void)g_execBCalls;
    InvalidateClOpsForTest(obj);
    mh::track::OnCmdDestroyed(obj);
    delete obj;
    delete vt;
    delete vt2;
}

// ---------------------------------------------------------------------------
// 7. Cache TLS de ClState tras destroy/reuse de direccion
// ---------------------------------------------------------------------------
void TestClStateTlsReuse() {
    using namespace mh::track;
    const uintptr_t base = 0xFEED3003ull;
    void* cl = reinterpret_cast<void*>(base);
    OnCmdDestroyed(cl);
    auto a = GetClState(cl);
    Check(a != nullptr, "cl tls: estado creado");
    const uint64_t idA = a->id;
    Check(FindClState(cl) == a, "cl tls: hit TLS devuelve mismo estado");
    a.reset();
    OnCmdDestroyed(cl);
    Check(FindClState(cl) == nullptr, "cl tls: destroy invalida TLS (no devuelve obsoleto)");
    auto b = GetClState(cl);
    Check(b != nullptr && b->id != idA, "cl tls: reuso de direccion crea estado nuevo");
    const uint64_t idB = b->id;
    b.reset();
    std::atomic<int> stale{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 64; ++i) {
                auto s = FindClState(cl);
                if (!s || s->id != idB) ++stale;
            }
        });
    }
    for (auto& th : threads) th.join();
    Check(stale.load() == 0, "cl tls: 4 hilos ven estado vigente (sin stale)");
    OnCmdDestroyed(cl);
    Check(FindClState(cl) == nullptr, "cl tls: sin fuga tras destroy final");
}

// ---------------------------------------------------------------------------
// 8. Cache EmuPso por CL + generacion global
// ---------------------------------------------------------------------------
void TestEmuPsoCacheGeneration() {
    using namespace mh::track;
    const uintptr_t base = 0xFEED3004ull;
    void* cl = reinterpret_cast<void*>(base);
    OnCmdDestroyed(cl);
    OnCmdReset(cl, nullptr);
    auto s = GetClState(cl);
    void* key1 = reinterpret_cast<void*>(static_cast<uintptr_t>(0xE101));
    void* key2 = reinterpret_cast<void*>(static_cast<uintptr_t>(0xE102));
    void* p1 = mh::emu::RegisterDummyEmuPsoForTest(key1, 0xA1ull);
    Check(p1 != nullptr, "pso cache: registrar key1");
    s->pso = key1;
    void* r1 = mh::emu::ResolveCachedEmuPsoForTest(cl);
    Check(r1 == p1, "pso cache: miss inicial devuelve EmuPso de key1");
    Check(s->emuPsoKey == key1 && s->emuPsoHold && s->emuPsoGen != 0,
          "pso cache: cache por CL rellena key/hold/gen");
    const uint64_t gen1 = s->emuPsoGen;
    void* r2 = mh::emu::ResolveCachedEmuPsoForTest(cl);
    Check(r2 == p1 && s->emuPsoGen == gen1, "pso cache: hit por CL sin cambiar generacion");

    mh::emu::UnregisterEmuPsoForTest(key1);
    void* r3 = mh::emu::ResolveCachedEmuPsoForTest(cl);
    Check(r3 == nullptr, "pso cache: tras unregister la cache no devuelve el PSO borrado");

    void* p2 = mh::emu::RegisterDummyEmuPsoForTest(key1, 0xA2ull);
    Check(p2 != nullptr && p2 != p1, "pso cache: nueva instancia para misma key");
    void* r4 = mh::emu::ResolveCachedEmuPsoForTest(cl);
    Check(r4 == p2 && s->emuPsoGen != gen1, "pso cache: generacion nueva invalida el hold antiguo");
    mh::emu::UnregisterEmuPsoForTest(key1);

    void* pKey2 = mh::emu::RegisterDummyEmuPsoForTest(key2, 0xB1ull);
    s->pso = key2;
    void* r5 = mh::emu::ResolveCachedEmuPsoForTest(cl);
    Check(r5 == pKey2 && s->emuPsoKey == key2, "pso cache: cambio de PSO en CL re-resuelve");
    mh::emu::UnregisterEmuPsoForTest(key2);
    OnCmdDestroyed(cl);
}

// ---------------------------------------------------------------------------
// 9. Seleccion de variante sin pattern/key + cache compacta por CL
// ---------------------------------------------------------------------------
void TestVariantSelectionAndCache() {
    using namespace mh::emu;
    using namespace mh::track;

    std::vector<RsParamLayout> params;
    RsParamLayout p0;
    p0.type = static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS);
    p0.shaderRegister = 1;
    p0.space = 0;
    p0.numDwords = 4;
    params.push_back(p0);

    BindState bs;
    bs.args.resize(1);
    bs.args[0].kind = RootArg::Consts;
    bs.args[0].consts = {2u, 0u, 0u, 0u};

    VariantSelectionTest sel = EvaluateVariantSelectionForTest(bs, params, true, 0x1234ull, 2, 2, false, true, true);
    Check(sel.validGroupMatch && sel.indexEvidence && sel.inferredIndexSize == 2 && !sel.indexMismatch &&
              sel.choice == static_cast<int32_t>(VariantChoice::kFast),
          "variant: b1[0]=2 -> evidencia index 2, FAST");

    VariantSelectionTest selNoGroup =
        EvaluateVariantSelectionForTest(bs, params, false, 0, 0, 0, false, true, true);
    Check(!selNoGroup.validGroupMatch && selNoGroup.indexEvidence &&
              selNoGroup.choice == static_cast<int32_t>(VariantChoice::kFallback),
          "variant: sin grupo valido degrada a FALLBACK");

    BindState bsNoEv;
    bsNoEv.args.resize(1);
    bsNoEv.args[0].kind = RootArg::Consts;
    bsNoEv.args[0].consts = {3u};
    VariantSelectionTest selAuto =
        EvaluateVariantSelectionForTest(bsNoEv, params, false, 0, 0, 0, true, true, true);
    Check(selAuto.validGroupMatch && !selAuto.indexEvidence &&
              selAuto.choice == static_cast<int32_t>(VariantChoice::kFast),
          "variant: auto-fast sin evidencia -> FAST");

    bs.args[0].consts[0] = 4u;
    VariantSelectionTest selMis =
        EvaluateVariantSelectionForTest(bs, params, true, 0x1234ull, 2, 2, false, true, true);
    Check(selMis.indexEvidence && selMis.inferredIndexSize == 4 && selMis.indexMismatch &&
              selMis.choice == static_cast<int32_t>(VariantChoice::kFallback),
          "variant: mismatch 4 vs 2 degrada a FALLBACK");

    const uintptr_t base = 0xFEED3005ull;
    void* cl = reinterpret_cast<void*>(base);
    OnCmdDestroyed(cl);
    OnCmdReset(cl, nullptr);
    auto s = GetClState(cl);
    s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0xE201));
    s->stateVer = 10;
    s->gfx.args = bs.args;
    VariantSelectionTest c1 =
        VariantSelectionCachedForTest(*s, 7, params, true, 0x1234ull, 2, 2, false, true, true, false);
    Check(c1.indexEvidence && c1.inferredIndexSize == 4, "variant cache: primera evaluacion (4)");
    Check(s->emuVariantCacheValid && s->emuVariantStateVer == 10 && s->emuVariantPso == s->pso &&
              s->emuVariantPsoGen == 7 && s->emuVariantIndexEvidence && s->emuVariantInferredIndexSize == 4,
          "variant cache: campos compactos rellenos");

    s->gfx.args[0].consts[0] = 2u;
    VariantSelectionTest c2 =
        VariantSelectionCachedForTest(*s, 7, params, true, 0x1234ull, 2, 2, false, true, true, false);
    Check(c2.inferredIndexSize == 4, "variant cache: hit no re-evalua sin cambio de version");

    s->stateVer = 11;
    VariantSelectionTest c3 =
        VariantSelectionCachedForTest(*s, 7, params, true, 0x1234ull, 2, 2, false, true, true, false);
    Check(c3.inferredIndexSize == 2 && !c3.indexMismatch, "variant cache: bump stateVer re-evalua");

    s->gfx.args[0].consts[0] = 4u;
    VariantSelectionTest c4 =
        VariantSelectionCachedForTest(*s, 7, params, true, 0x1234ull, 2, 2, false, true, true, true);
    Check(c4.inferredIndexSize == 4, "variant cache: refresh=true fuerza re-evaluacion");
    OnCmdDestroyed(cl);
}

// ---------------------------------------------------------------------------
// 10. Delta-binding por RootArg
// ---------------------------------------------------------------------------
struct BindCounters {
    int calls = 0;
    int cbv = 0;
    int consts = 0;
    int table = 0;
    int srv = 0;
    int uav = 0;
};
BindCounters g_bindC;

void STDMETHODCALLTYPE BindSetConsts(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT) {
    ++g_bindC.calls;
    ++g_bindC.consts;
}
void STDMETHODCALLTYPE BindSetCbv(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) {
    ++g_bindC.calls;
    ++g_bindC.cbv;
}
void STDMETHODCALLTYPE BindSetSrv(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) {
    ++g_bindC.calls;
    ++g_bindC.srv;
}
void STDMETHODCALLTYPE BindSetUav(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) {
    ++g_bindC.calls;
    ++g_bindC.uav;
}
void STDMETHODCALLTYPE BindSetTable(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE) {
    ++g_bindC.calls;
    ++g_bindC.table;
}
void STDMETHODCALLTYPE BindSetConstsC(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT) {
    ++g_bindC.calls;
    ++g_bindC.consts;
}
void STDMETHODCALLTYPE BindSetCbvC(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) {
    ++g_bindC.calls;
    ++g_bindC.cbv;
}
void STDMETHODCALLTYPE BindSetSrvC(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) {
    ++g_bindC.calls;
    ++g_bindC.srv;
}
void STDMETHODCALLTYPE BindSetUavC(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) {
    ++g_bindC.calls;
    ++g_bindC.uav;
}
void STDMETHODCALLTYPE BindSetTableC(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE) {
    ++g_bindC.calls;
    ++g_bindC.table;
}

mh::emu::EmuClOps MakeBindOps() {
    mh::emu::EmuClOps o;
    o.setGraphicsRoot32BitConstants = &BindSetConsts;
    o.setGraphicsRootConstantBufferView = &BindSetCbv;
    o.setGraphicsRootShaderResourceView = &BindSetSrv;
    o.setGraphicsRootUnorderedAccessView = &BindSetUav;
    o.setGraphicsRootDescriptorTable = &BindSetTable;
    o.setComputeRoot32BitConstants = &BindSetConstsC;
    o.setComputeRootConstantBufferView = &BindSetCbvC;
    o.setComputeRootShaderResourceView = &BindSetSrvC;
    o.setComputeRootUnorderedAccessView = &BindSetUavC;
    o.setComputeRootDescriptorTable = &BindSetTableC;
    return o;
}

mh::track::BindState MakeNineGfxArgs() {
    using namespace mh::track;
    BindState b;
    b.args.resize(9);
    b.args[0].kind = RootArg::Consts;
    b.args[0].consts = {1, 2, 3, 4};
    b.args[1].kind = RootArg::Table;
    b.args[1].value = 0xAA;
    b.args[2].kind = RootArg::Consts;
    b.args[2].consts = {5, 6, 7, 8};
    b.args[3].kind = RootArg::Srv;
    b.args[3].value = 0x2000;
    b.args[4].kind = RootArg::Cbv;
    b.args[4].value = 0x3000;
    for (int i = 5; i < 9; ++i) {
        b.args[i].kind = RootArg::Consts;
        b.args[i].consts = {static_cast<UINT>(10 + i), 10, 11, 12};
    }
    return b;
}

void TestDeltaBinding() {
    using namespace mh::track;
    using namespace mh::emu;
    const std::vector<int32_t> map = {0, 1, 2, 3, 4, 5, 6, 7, 8};
    const std::vector<std::pair<uint32_t, uint32_t>> shrink = {{0u, 4u}};
    const std::vector<std::pair<UINT, uint64_t>> shrinkVas = {{0u, 0x1000ull}};
    const EmuClOps ops = MakeBindOps();

    const uintptr_t base = 0xFEED3006ull;
    void* clv = reinterpret_cast<void*>(base);
    OnCmdDestroyed(clv);
    OnCmdReset(clv, nullptr);
    auto s = GetClState(clv);
    s->gfx = MakeNineGfxArgs();

    g_bindC = BindCounters{};
    BindRootArgsImplTrackedForTest(ClPtr(clv), ops, s->gfx, true, &map, &shrink, &shrinkVas,
                                   &s->emuBoundGfxArgs);
    Check(g_bindC.calls == 9 && g_bindC.consts == 5 && g_bindC.cbv == 2 && g_bindC.table == 1 &&
              g_bindC.srv == 1,
          "delta: primer bind emite 9 root args (param0 shrink->CBV)");
    Check(s->emuBoundGfxArgs.size() == 9, "delta: cache con 9 RootArg");

    g_bindC = BindCounters{};
    BindRootArgsImplTrackedForTest(ClPtr(clv), ops, s->gfx, true, &map, &shrink, &shrinkVas,
                                   &s->emuBoundGfxArgs);
    Check(g_bindC.calls == 0, "delta: mismo arg => 0 llamadas driver");

    s->gfx.args[2].consts[0] = 99;
    g_bindC = BindCounters{};
    BindRootArgsImplTrackedForTest(ClPtr(clv), ops, s->gfx, true, &map, &shrink, &shrinkVas,
                                   &s->emuBoundGfxArgs);
    Check(g_bindC.calls == 1 && g_bindC.consts == 1, "delta: cambio de un arg => 1 llamada");

    s->gfx.args[0].consts[1] = 42;
    g_bindC = BindCounters{};
    BindRootArgsImplTrackedForTest(ClPtr(clv), ops, s->gfx, true, &map, &shrink, &shrinkVas,
                                   &s->emuBoundGfxArgs);
    Check(g_bindC.calls == 1 && g_bindC.cbv == 1, "delta: cambio en Consts shrink => 1 CBV");

    OnCmdSetRootSignature(clv, true, reinterpret_cast<void*>(static_cast<uintptr_t>(0x4000)));
    Check(s->emuBoundGfxArgs.empty(), "delta: cambio de RS limpia cache delta");
    s->gfx = MakeNineGfxArgs();
    g_bindC = BindCounters{};
    BindRootArgsImplTrackedForTest(ClPtr(clv), ops, s->gfx, true, &map, &shrink, &shrinkVas,
                                   &s->emuBoundGfxArgs);
    Check(g_bindC.calls == 9, "delta: cambio de RS => full rebind 9 llamadas");

    g_bindC = BindCounters{};
    std::vector<BoundRootArg> noShrinkCache;
    BindRootArgsImplTrackedForTest(ClPtr(clv), ops, s->gfx, true, &map, nullptr, nullptr, &noShrinkCache);
    Check(g_bindC.calls == 9 && g_bindC.cbv == 1 && g_bindC.consts == 6,
          "delta: sin shrink no hay CBV dedicado (param0 consts, CBV directo de param4)");
    OnCmdDestroyed(clv);
}

// ---------------------------------------------------------------------------
// 11. Microbenchmark CPU (delta-binding 4 hilos/4 CLs x 5000 draws)
// ---------------------------------------------------------------------------
struct MicroStats {
    std::atomic<uint64_t> calls{0};
};
MicroStats g_micro;

void STDMETHODCALLTYPE MicroConsts(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT) {
    g_micro.calls.fetch_add(1, std::memory_order_relaxed);
}
void STDMETHODCALLTYPE MicroCbv(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) {
    g_micro.calls.fetch_add(1, std::memory_order_relaxed);
}
void STDMETHODCALLTYPE MicroSrv(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) {
    g_micro.calls.fetch_add(1, std::memory_order_relaxed);
}
void STDMETHODCALLTYPE MicroTable(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE) {
    g_micro.calls.fetch_add(1, std::memory_order_relaxed);
}

void RunDeltaMicrobench() {
    using namespace mh::track;
    using namespace mh::emu;
    constexpr int kThreads = 4;
    constexpr int kDraws = 5000;
    EmuClOps ops;
    ops.setGraphicsRoot32BitConstants = &MicroConsts;
    ops.setGraphicsRootConstantBufferView = &MicroCbv;
    ops.setGraphicsRootShaderResourceView = &MicroSrv;
    ops.setGraphicsRootDescriptorTable = &MicroTable;
    const std::vector<int32_t> map = {0, 1, 2, 3, 4, 5, 6, 7, 8};
    const std::vector<std::pair<uint32_t, uint32_t>> shrink = {{0u, 4u}};
    const std::vector<std::pair<UINT, uint64_t>> shrinkVas = {{0u, 0x1000ull}};
    const std::vector<uintptr_t> addrs = {0xFEED3100ull, 0xFEED3110ull, 0xFEED3120ull, 0xFEED3130ull};
    for (uintptr_t a : addrs) {
        void* cl = reinterpret_cast<void*>(a);
        mh::track::OnCmdDestroyed(cl);
        mh::track::OnCmdReset(cl, nullptr);
        auto s = mh::track::GetClState(cl);
        s->gfx = MakeNineGfxArgs();
        s->emuBoundGfxArgs.clear();
    }
    g_micro.calls.store(0);
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> threads;
    for (uintptr_t a : addrs) {
        threads.emplace_back([a, &ops, &map, &shrink, &shrinkVas]() {
            void* cl = reinterpret_cast<void*>(a);
            auto s = mh::track::GetClState(cl);
            for (int k = 0; k < kDraws; ++k) {
                mh::track::OnCmdRootConst1(cl, true, 0, static_cast<UINT>(k), 0);
                BindRootArgsImplTrackedForTest(static_cast<ID3D12GraphicsCommandList*>(cl), ops, s->gfx, true,
                                               &map, &shrink, &shrinkVas, &s->emuBoundGfxArgs);
            }
        });
    }
    for (auto& th : threads) th.join();
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
    const uint64_t calls = g_micro.calls.load();
    const uint64_t baseline = static_cast<uint64_t>(kThreads) * kDraws * 9ull;
    const uint64_t expected = static_cast<uint64_t>(kThreads) * (kDraws + 8ull);
    const double usPerDraw = ms * 1000.0 / (static_cast<double>(kThreads) * kDraws);
    std::printf("[microbench] threads=%d draws=%d ops_calls=%llu baseline_full_rebind=%llu "
                "us_per_draw=%.3f\n",
                kThreads, kThreads * kDraws, static_cast<unsigned long long>(calls),
                static_cast<unsigned long long>(baseline), usPerDraw);
    Check(calls == expected, "microbench: delta binding emite 9 iniciales + 1 cambiado por draw");
    Check(calls * 4ull < baseline, "microbench: delta reduce llamadas driver >4x");
    Check(ms < 5000.0, "microbench: < 5 s en Release");

    for (uintptr_t a : addrs) {
        void* cl = reinterpret_cast<void*>(a);
        auto s = mh::track::FindClState(cl);
        s->gfx = MakeNineGfxArgs();
        s->emuBoundGfxArgs.clear();
    }
    g_micro.calls.store(0);
    const auto tb = std::chrono::steady_clock::now();
    threads.clear();
    for (uintptr_t a : addrs) {
        threads.emplace_back([a, &ops, &map, &shrink, &shrinkVas]() {
            void* cl = reinterpret_cast<void*>(a);
            auto s = mh::track::GetClState(cl);
            for (int k = 0; k < kDraws; ++k) {
                mh::track::OnCmdRootConst1(cl, true, 0, static_cast<UINT>(k + 7), 0);
                s->emuBoundGfxArgs.clear();
                BindRootArgsImplTrackedForTest(static_cast<ID3D12GraphicsCommandList*>(cl), ops, s->gfx, true,
                                               &map, &shrink, &shrinkVas, &s->emuBoundGfxArgs);
            }
        });
    }
    for (auto& th : threads) th.join();
    const auto elapsedB = std::chrono::steady_clock::now() - tb;
    const double msB = std::chrono::duration<double, std::milli>(elapsedB).count();
    const uint64_t callsB = g_micro.calls.load();
    const double usB = msB * 1000.0 / (static_cast<double>(kThreads) * kDraws);
    std::printf("[microbench] baseline_full_rebind ops_calls=%llu us_per_draw=%.3f\n",
                static_cast<unsigned long long>(callsB), usB);
    Check(callsB == baseline, "microbench: baseline full rebind 180000 llamadas");
    for (uintptr_t a : addrs) {
        void* cl = reinterpret_cast<void*>(a);
        mh::track::OnCmdDestroyed(cl);
    }
}

void TestUploadSlotCleanupAndTopoFenceRoute() {
    using namespace mh::track;
    using namespace mh::emu;
    const uintptr_t devKey = 0xFEED3200ull;
    const uintptr_t clKey = 0xFEED3201ull;
    void* dev = reinterpret_cast<void*>(devKey);
    void* cl = reinterpret_cast<void*>(clKey);
    OnCmdDestroyed(cl);
    OnCmdReset(cl, nullptr);
    DebugCreateEmuDeviceForTest(dev, 16u);
    // Reserva 2 slots con emuDevice fijado (patron tier0/upload).
    Check(DebugReserveUploadSlotsForTest(dev, cl, 2u), "upload cleanup: reserva 2 slots");
    auto s = GetClState(cl);
    Check(s && s->emuDevice == dev, "upload cleanup: emuDevice fijado en ClState");
    Check(DebugUploadRingReservedCount(reinterpret_cast<ID3D12Device*>(dev)) == 2u,
          "upload cleanup: 2 slots reservados en el ring");
    OnClReset(cl);
    Check(DebugUploadRingReservedCount(reinterpret_cast<ID3D12Device*>(dev)) == 0u,
          "upload cleanup: OnClReset libera slots del emuDevice");
    Check(s->emuUploadSlots.empty() && s->emuDevice == nullptr,
          "upload cleanup: OnClReset limpia tracking de slots/device");

    // Segunda ronda por OnClDestroyed.
    OnCmdReset(cl, nullptr);
    Check(DebugReserveUploadSlotsForTest(dev, cl, 1u), "upload cleanup: reserva 1 slot (destroy)");
    Check(DebugUploadRingReservedCount(reinterpret_cast<ID3D12Device*>(dev)) == 1u,
          "upload cleanup: 1 slot reservado antes de destroy");
    OnClDestroyed(cl);
    Check(DebugUploadRingReservedCount(reinterpret_cast<ID3D12Device*>(dev)) == 0u,
          "upload cleanup: OnClDestroyed libera slots del emuDevice");

    // Ruta TopologyCache con/sin fence dedicada.
    Check(!TopoCacheRouteAllowedForTest(true, false, false), "topo route: sin fence deshabilitada");
    Check(!TopoCacheRouteAllowedForTest(true, true, true), "topo route: enhanced barriers deshabilita");
    Check(TopoCacheRouteAllowedForTest(true, false, true), "topo route: permitida con fence");
    Check(!TopoCacheRouteAllowedForTest(false, false, true), "topo route: cache off deshabilita");

    DebugDestroyEmuDeviceForTest(dev);
    OnCmdDestroyed(cl);
}

void TestV0109Block3Unit() {
    TestStageFlags();
    TestDeferralMatrix();
    TestRootSignatureAndPipelineState();
    TestNonDeferredCommandsRestore();
    TestPrepareNewIsolation();
    TestOpsCacheTlsEpoch();
    TestClStateTlsReuse();
    TestEmuPsoCacheGeneration();
    TestVariantSelectionAndCache();
    TestDeltaBinding();
    TestUploadSlotCleanupAndTopoFenceRoute();
    RunDeltaMicrobench();
}

}  // namespace

int test_v0109_block3_main() {
    g_failures = 0;
    TestV0109Block3Unit();
    if (g_failures) {
        std::fprintf(stderr, "test_v0109_block3: %d fallo(s)\n", g_failures);
        return 1;
    }
    std::printf("test_v0109_block3: OK\n");
    return 0;
}

// CLI --cpu-microbench: 4 hilos / 4 CLs x 5000 draws intercalados
// (DispatchMesh hook + SetGraphicsRoot* diferidos), resultado determinista y
// reporte de tiempo/llamadas driver.
int test_v0109_block3_microbench_main() {
    using namespace mh::proxy_test;
    constexpr int kThreads = 4;
    constexpr int kIters = 5000;
    std::vector<FakeClObj*> objs;
    std::vector<Vt81*> vts;
    std::vector<void*> cls;
    for (int i = 0; i < kThreads; ++i) {
        Vt81* vt = nullptr;
        FakeClObj* obj = MakeHookedFakeCl(&vt);
        void* cl = obj;
        SeedHostState(cl, true, false);
        objs.push_back(obj);
        vts.push_back(vt);
        cls.push_back(cl);
    }
    g_st.Reset();
    std::atomic<uint64_t> tlsHits{0};
    std::atomic<uint64_t> tlsMisses{0};
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            Vt81* vt = vts[static_cast<size_t>(t)];
            ID3D12GraphicsCommandList* cl =
                reinterpret_cast<ID3D12GraphicsCommandList*>(objs[static_cast<size_t>(t)]);
            ID3D12GraphicsCommandList6* cl6 =
                reinterpret_cast<ID3D12GraphicsCommandList6*>(objs[static_cast<size_t>(t)]);
            using FnDispatchMesh = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList6*, UINT, UINT, UINT);
            using FnTable = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT,
                                                     D3D12_GPU_DESCRIPTOR_HANDLE);
            using FnCbv = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT,
                                                   D3D12_GPU_VIRTUAL_ADDRESS);
            for (int i = 0; i < kIters; ++i) {
                reinterpret_cast<FnDispatchMesh>(vt->s[79])(cl6, 1, 1, 1);
                reinterpret_cast<FnTable>(vt->s[32])(
                    cl, 0, D3D12_GPU_DESCRIPTOR_HANDLE{static_cast<uint64_t>(i) + 1ull});
                reinterpret_cast<FnCbv>(vt->s[38])(cl, 1, static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(i + 1));
            }
            tlsHits.fetch_add(ClOpsTlsHitsForTest(), std::memory_order_relaxed);
            tlsMisses.fetch_add(ClOpsTlsMissesForTest(), std::memory_order_relaxed);
        });
    }
    for (auto& th : threads) th.join();
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
    const uint64_t draws = static_cast<uint64_t>(kThreads) * kIters;
    const double usPerDraw = ms * 1000.0 / static_cast<double>(draws);

    const int driverCalls = g_st.psoCalls + g_st.cmpRsCalls + g_st.gfxRsCalls + g_st.ibCalls +
                            g_st.topoCalls + g_st.rootFwdTotal;
    bool deterministic = true;
    for (int i = 0; i < kThreads; ++i) {
        auto s = mh::track::FindClState(cls[static_cast<size_t>(i)]);
        if (!s) {
            deterministic = false;
            break;
        }
        const auto t = (s->gfx.args.size() > 0) ? s->gfx.args[0] : mh::track::RootArg{};
        const auto c = (s->gfx.args.size() > 1) ? s->gfx.args[1] : mh::track::RootArg{};
        if (t.kind != mh::track::RootArg::Table || t.value != static_cast<uint64_t>(kIters) ||
            c.kind != mh::track::RootArg::Cbv || c.value != static_cast<uint64_t>(kIters)) {
            deterministic = false;
            break;
        }
    }
    std::printf("bench_v0_10_9: %llu interleaved DispatchMesh+SetGraphicsRoot* in %.2f ms = %.2f us/draw "
                "(driver_calls=%d, tls_hits=%llu, tls_misses=%llu)\n",
                static_cast<unsigned long long>(draws), ms, usPerDraw, driverCalls,
                static_cast<unsigned long long>(tlsHits.load()),
                static_cast<unsigned long long>(tlsMisses.load()));
    bool ok = deterministic && driverCalls == 0 && ms < 5000.0;
    if (!ok) {
        std::fprintf(stderr, "FAIL test_v0109_block3_microbench: deterministic=%d driver_calls=%d ms=%.2f\n",
                     deterministic ? 1 : 0, driverCalls, ms);
    }
    for (int i = 0; i < kThreads; ++i) {
        CleanupFakeCl(cls[static_cast<size_t>(i)]);
        delete objs[static_cast<size_t>(i)];
        delete vts[static_cast<size_t>(i)];
    }
    if (ok) std::printf("test_v0109_block3_microbench: OK\n");
    return ok ? 0 : 1;
}
