// Pruebas unitarias Hotfix v0.10.9 (Bloque 1, paridad Rust v0.10.9):
//  - gfx_cbv_shrink en root signatures (63 DW real, orden/empates, fallback
//    a intento 2 sin MESH, computeBlob invariante)
//  - PlanShrinkConstPayloads / FillShrinkConstSlot / BindRootArgsImpl
//    (Consts->CBV con VA de slot 256B-aligned, Cbv directo, sin shrink en host)
//  - SANITIZED_PS_AUX_MIX y sanitizado de PS SV_Barycentrics por dispositivo
//    (override de test, cache por fast_hash64, Used/no aplica sin cachear)
#include <windows.h>
#define CINTERFACE
#include <d3d12.h>
#undef CINTERFACE

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/track.h"
#include "../../src/dxil/dxc_com.h"
#include "../../src/dxil/ps_sanitize.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0109_block1: %s\n", what);
        ++g_failures;
    }
}

void CheckS(bool cond, const std::string& what) { Check(cond, what.c_str()); }

using namespace mh::emu;

// ---------------------------------------------------------------------------
// API de root signatures del sistema (System32\d3d12.dll, carga dinamica)
// ---------------------------------------------------------------------------
struct RsApi {
    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE ser = nullptr;
    PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER deser = nullptr;
    bool ok = false;
};

RsApi& GetRsApi() {
    static RsApi api;
    static bool tried = false;
    if (tried) return api;
    tried = true;
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n == 0 || static_cast<size_t>(n) + 12u >= MAX_PATH) return api;
    std::wstring path(sys);
    path += L"\\d3d12.dll";
    HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryW(path.c_str());
    if (!mod) return api;
    api.ser = reinterpret_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12SerializeVersionedRootSignature")));
    api.deser = reinterpret_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateVersionedRootSignatureDeserializer")));
    api.ok = api.ser != nullptr && api.deser != nullptr;
    if (api.ok) SetRootSigApi(api.ser, api.deser);
    return api;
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

D3D12_DESCRIPTOR_RANGE1& TableRangeStorage(UINT reg) {
    static D3D12_DESCRIPTOR_RANGE1 ranges[6];
    static bool init = false;
    if (!init) {
        init = true;
        for (UINT i = 0; i < 6; ++i) {
            std::memset(&ranges[i], 0, sizeof(ranges[i]));
            ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[i].NumDescriptors = 1;
            ranges[i].BaseShaderRegister = i;
            ranges[i].RegisterSpace = 0;
            ranges[i].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
            ranges[i].OffsetInDescriptorsFromTableStart = 0;
        }
    }
    return ranges[reg % 6u];
}

D3D12_ROOT_PARAMETER1 TableParam(UINT reg, D3D12_SHADER_VISIBILITY vis) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p.DescriptorTable.NumDescriptorRanges = 1;
    p.DescriptorTable.pDescriptorRanges = &TableRangeStorage(reg);
    p.ShaderVisibility = vis;
    return p;
}

D3D12_STATIC_SAMPLER_DESC Sampler(UINT reg, D3D12_SHADER_VISIBILITY vis) {
    D3D12_STATIC_SAMPLER_DESC s{};
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    s.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MipLODBias = 0.0f;
    s.MaxAnisotropy = 1;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    s.MinLOD = 0.0f;
    s.MaxLOD = 3.4f;
    s.ShaderRegister = reg;
    s.RegisterSpace = 0;
    s.ShaderVisibility = vis;
    return s;
}

bool SerializeRs(const RsApi& api, const D3D12_ROOT_PARAMETER1* params, UINT numParams,
                 const D3D12_STATIC_SAMPLER_DESC* samplers, UINT numSamplers, uint32_t flags,
                 std::vector<uint8_t>& out) {
    out.clear();
    if (!api.ser) return false;
    D3D12_ROOT_SIGNATURE_DESC1 d1{};
    d1.NumParameters = numParams;
    d1.pParameters = numParams ? params : nullptr;
    d1.NumStaticSamplers = numSamplers;
    d1.pStaticSamplers = numSamplers ? samplers : nullptr;
    d1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(flags);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = d1;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = api.ser(&vd, &blob, &err);
    if (err) err->lpVtbl->Release(err);
    if (FAILED(hr) || !blob) {
        if (blob) blob->lpVtbl->Release(blob);
        return false;
    }
    const void* p = blob->lpVtbl->GetBufferPointer(blob);
    const SIZE_T n = blob->lpVtbl->GetBufferSize(blob);
    if (p && n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        out.assign(b, b + n);
    }
    blob->lpVtbl->Release(blob);
    return !out.empty();
}

constexpr GUID kIIDVersionedRsDeserializer = {
    0x7F91CE67u, 0x090Cu, 0x4BB7u, {0xB7u, 0x8Eu, 0xEDu, 0x8Fu, 0xF2u, 0xE3u, 0x1Du, 0xA0u}};

struct InspectedRs {
    bool ok = false;
    UINT flags = 0;
    uint32_t cost = 0;
    std::vector<UINT> paramTypes;
    std::vector<UINT> paramVis;
    std::vector<UINT> paramRegs;
    std::vector<UINT> paramSpaces;
};

uint32_t TestRootCost(const D3D12_ROOT_PARAMETER1& p) {
    switch (p.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: return 1u;
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: return p.Constants.Num32BitValues;
    default: return 2u;
    }
}

bool InspectRs(const RsApi& api, const std::vector<uint8_t>& blob, InspectedRs& out) {
    out = InspectedRs{};
    if (!api.deser || blob.empty()) return false;
    ID3D12VersionedRootSignatureDeserializer* des = nullptr;
    const HRESULT hr =
        api.deser(blob.data(), blob.size(), kIIDVersionedRsDeserializer, reinterpret_cast<void**>(&des));
    if (FAILED(hr) || !des || !des->lpVtbl) return false;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
    const HRESULT hr2 = des->lpVtbl->GetRootSignatureDescAtVersion(des, D3D_ROOT_SIGNATURE_VERSION_1_1, &vd);
    if (FAILED(hr2) || !vd) {
        des->lpVtbl->Release(des);
        return false;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& d = vd->Desc_1_1;
    out.ok = true;
    out.flags = d.Flags;
    for (UINT i = 0; i < d.NumParameters; ++i) {
        const D3D12_ROOT_PARAMETER1& p = d.pParameters[i];
        out.paramTypes.push_back(static_cast<UINT>(p.ParameterType));
        out.paramVis.push_back(static_cast<UINT>(p.ShaderVisibility));
        out.cost += TestRootCost(p);
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            out.paramRegs.push_back(p.Constants.ShaderRegister);
            out.paramSpaces.push_back(p.Constants.RegisterSpace);
        } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            out.paramRegs.push_back(0u);
            out.paramSpaces.push_back(0u);
        } else {
            out.paramRegs.push_back(p.Descriptor.ShaderRegister);
            out.paramSpaces.push_back(p.Descriptor.RegisterSpace);
        }
    }
    des->lpVtbl->Release(des);
    return true;
}

// ---------------------------------------------------------------------------
// gfx_cbv_shrink: forma real 63 DW (17 params), flags y computeBlob estable
// ---------------------------------------------------------------------------
std::vector<D3D12_ROOT_PARAMETER1> Synthetic63DwParams() {
    std::vector<D3D12_ROOT_PARAMETER1> params;
    // MESH params 0..7: coste 20 + 2 + 6 = 28.
    params.push_back(ConstParam(0, 20, D3D12_SHADER_VISIBILITY_MESH));
    params.push_back(CbvParam(1, D3D12_SHADER_VISIBILITY_MESH));
    for (UINT r = 0; r < 6u; ++r) params.push_back(TableParam(r, D3D12_SHADER_VISIBILITY_MESH));
    // PIXEL params 8..16: coste 20 + 14 + 1 = 35.
    params.push_back(ConstParam(0, 20, D3D12_SHADER_VISIBILITY_PIXEL));
    for (UINT r = 1; r < 8u; ++r) params.push_back(CbvParam(r, D3D12_SHADER_VISIBILITY_PIXEL));
    params.push_back(TableParam(0, D3D12_SHADER_VISIBILITY_PIXEL));
    return params;
}

void TestRootSigReal63Dw() {
    RsApi& api = GetRsApi();
    Check(api.ok, "rs63: System32 d3d12.dll con serialize/deserializer");
    if (!api.ok) return;

    const std::vector<D3D12_ROOT_PARAMETER1> params = Synthetic63DwParams();
    Check(params.size() == 17u, "rs63: 17 parametros");
    Check(GfxRootSignatureFlags(0xd1eu) == 0xc01u, "flags: 0xd1e -> gfx 0xc01 (heap-direct + ALLOW_IA)");
    Check((0xd1eu & 0xc00u) == 0xc00u, "flags: compute preserva solo heap-direct 0xc00");
    Check(GfxRootSignatureFlags(0x011eu) == 0x1u, "flags: 0x11e -> gfx 0x1 (DENY limpiado)");
    Check(GfxRootSignatureFlags(0x41u) == 0x41u, "flags: ALLOW_STREAM_OUTPUT conservado + ALLOW_IA");
    Check((GfxRootSignatureFlags(0x10000u | 0x20000u) & 0x30000u) == 0u,
          "flags: DENY locales (mesh/amp) limpiados");

    std::vector<uint8_t> blob;
    uint32_t chosenFlags = 0u;
    for (uint32_t f : {0x0d1eu, 0x011eu}) {
        if (SerializeRs(api, params.data(), static_cast<UINT>(params.size()), nullptr, 0, f, blob)) {
            chosenFlags = f;
            break;
        }
    }
    Check(chosenFlags != 0u && !blob.empty(), "rs63: serializa RS sintetica (0xd1e o 0x11e)");
    if (blob.empty()) return;

    RootSigRewrite rw;
    Check(BuildRootSignatureVariants(blob.data(), blob.size(), rw, false), "rs63: variantes construidas");
    Check(rw.rewriteGfx && !rw.gfxBlob.empty() && !rw.computeBlob.empty(), "rs63: gfx/compute blobs");
    Check(rw.offIsCbv == false, "rs63: full mode (aux 12 DW, gfx 57 DW)");
    Check(rw.origFlags == chosenFlags, "rs63: origFlags preservado");
    Check(rw.numParams == 17u, "rs63: numParams 17");
    Check((rw.gfxCbvShrink == std::vector<std::pair<uint32_t, uint32_t>>{{0u, 20u}}),
          "rs63: gfxCbvShrink == [(0,20)]");
    std::vector<int32_t> expectedGfxMap(17);
    for (int32_t i = 0; i < 17; ++i) expectedGfxMap[static_cast<size_t>(i)] = i;
    Check(rw.gfxParamMap == expectedGfxMap, "rs63: gfxParamMap identidad 0..16 (17 params)");
    std::vector<int32_t> expectedComputeMap(17, -1);
    for (int32_t i = 0; i < 8; ++i) expectedComputeMap[static_cast<size_t>(i)] = i;
    Check(rw.computeParamMap == expectedComputeMap, "rs63: computeParamMap 0..7 y -1 para PIXEL");

    const uint32_t expectGfxFlags = (chosenFlags == 0x0d1eu) ? 0xc01u : 0x1u;
    const uint32_t expectComputeFlags = (chosenFlags == 0x0d1eu) ? 0xc00u : 0u;
    Check(rw.gfxFlags == expectGfxFlags, "rs63: rw.gfxFlags esperado");
    Check(rw.computeFlags == expectComputeFlags, "rs63: rw.computeFlags esperado");
    Check(rw.emuUav == 8 && rw.emuArgsCompute == 10 && rw.emuOffCompute == 11 && rw.emuSrv == 18 &&
              rw.emuArgsGfx == 19 && rw.emuOffGfx == 20,
          "rs63: indices aux exactos (uav=8 srv=18 args_gfx=19 off_gfx=20 compute uav=8)");

    InspectedRs g;
    Check(InspectRs(api, rw.gfxBlob, g), "rs63: gfxBlob deserializable");
    Check(g.flags == expectGfxFlags, "rs63: gfxBlob flags");
    Check(g.cost == 57u, "rs63: gfx coste 57 (28+35-18+12)");
    Check(g.paramTypes.size() == 17u + 4u, "rs63: gfx 17 params + 4 aux");
    Check(g.paramTypes.size() >= 18u && g.paramTypes[0] == D3D12_ROOT_PARAMETER_TYPE_CBV,
          "rs63: param0 convertido a root CBV");
    Check(g.paramVis.size() >= 9u && g.paramVis[0] == static_cast<UINT>(D3D12_SHADER_VISIBILITY_VERTEX) &&
              g.paramVis[8] == static_cast<UINT>(D3D12_SHADER_VISIBILITY_PIXEL),
          "rs63: visibilidad param0 VERTEX y param8 PIXEL");
    Check(g.paramRegs.size() >= 9u && g.paramRegs[0] == 0u && g.paramRegs[8] == 0u,
          "rs63: registros param0/param8 b0 en space0");
    Check(g.paramTypes[17] == D3D12_ROOT_PARAMETER_TYPE_UAV, "rs63: aux u0 en indice 17");
    Check(g.paramTypes.size() >= 1u && g.paramTypes.back() == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
          "rs63: aux off full 32BIT_CONSTANTS");
    Check(g.paramSpaces.size() >= 1u && g.paramSpaces.back() == 999u, "rs63: aux b0 space999");

    InspectedRs c;
    Check(InspectRs(api, rw.computeBlob, c), "rs63: computeBlob deserializable");
    Check(c.flags == expectComputeFlags, "rs63: computeBlob flags");
    Check(c.cost == 40u, "rs63: compute coste 40 (28+12)");
    Check(c.paramTypes.size() == 8u + 4u, "rs63: compute 8 params + 4 aux");

    // computeBlob no depende de parametros PIXEL ni de la conversion GFX:
    // una RS con los mismos params MESH/ALL y sin PIXEL produce el mismo blob.
    {
        std::vector<D3D12_ROOT_PARAMETER1> noPixel;
        noPixel.push_back(ConstParam(0, 20, D3D12_SHADER_VISIBILITY_MESH));
        noPixel.push_back(CbvParam(1, D3D12_SHADER_VISIBILITY_MESH));
        for (UINT r = 0; r < 6u; ++r) noPixel.push_back(TableParam(r, D3D12_SHADER_VISIBILITY_MESH));
        std::vector<uint8_t> blob2;
        Check(SerializeRs(api, noPixel.data(), static_cast<UINT>(noPixel.size()), nullptr, 0, chosenFlags,
                          blob2),
              "rs63: serializa RS sin PIXEL");
        RootSigRewrite rw2;
        Check(BuildRootSignatureVariants(blob2.data(), blob2.size(), rw2, false),
              "rs63: variantes RS sin PIXEL");
        Check(!rw2.computeBlob.empty() && rw2.computeBlob == rw.computeBlob,
              "rs63: computeBlob identico sin parametros PIXEL");
    }
}

void TestRootSigShrinkOrderTieAndCompact() {
    RsApi& api = GetRsApi();
    if (!api.ok) return;
    // 3 consts de 4 DW (ahorro 2 cada uno, empate por indice ascendente) +
    // 16 CBVs ALL + 8 CBVs PIXEL: compute 40+12=52 cabe; gfx 60 no cabe en
    // full ni compact; encoge MESH(0) y PIXEL(1) -> gfx 56+8=64 compact.
    std::vector<D3D12_ROOT_PARAMETER1> params;
    params.push_back(ConstParam(0, 4, D3D12_SHADER_VISIBILITY_MESH));
    params.push_back(ConstParam(1, 4, D3D12_SHADER_VISIBILITY_PIXEL));
    params.push_back(ConstParam(2, 4, D3D12_SHADER_VISIBILITY_ALL));
    for (UINT r = 3; r < 19u; ++r) params.push_back(CbvParam(r, D3D12_SHADER_VISIBILITY_MESH));
    for (UINT r = 19; r < 27u; ++r) params.push_back(CbvParam(r, D3D12_SHADER_VISIBILITY_PIXEL));
    std::vector<uint8_t> blob;
    Check(SerializeRs(api, params.data(), static_cast<UINT>(params.size()), nullptr, 0, 0, blob),
          "tie: serializa RS");
    RootSigRewrite rw;
    Check(BuildRootSignatureVariants(blob.data(), blob.size(), rw, false), "tie: variantes construidas");
    Check(rw.offIsCbv == true, "tie: compact (8 DW overhead)");
    Check((rw.gfxCbvShrink ==
           std::vector<std::pair<uint32_t, uint32_t>>{{0u, 4u}, {1u, 4u}}),
          "tie: orden de ahorro descendente y empate por indice original ascendente");
    Check(rw.gfxParamMap.size() == params.size(), "tie: gfx conserva todos los params del intento 1");
    bool gfxIdentity = rw.gfxParamMap.size() == params.size();
    for (size_t i = 0; i < rw.gfxParamMap.size(); ++i) {
        if (rw.gfxParamMap[i] != static_cast<int32_t>(i)) gfxIdentity = false;
    }
    Check(gfxIdentity, "tie: gfxParamMap identidad");
    InspectedRs g, c;
    Check(InspectRs(api, rw.gfxBlob, g) && InspectRs(api, rw.computeBlob, c), "tie: blobs deserializables");
    Check(g.cost == 64u && c.cost == 48u, "tie: costes gfx 64 / compute 48 (compact)");
    Check(g.paramTypes.size() >= 3u && g.paramTypes[0] == D3D12_ROOT_PARAMETER_TYPE_CBV &&
              g.paramTypes[1] == D3D12_ROOT_PARAMETER_TYPE_CBV &&
              g.paramTypes[2] == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
          "tie: params 0/1 CBV, param 2 sigue siendo constantes");
}

void TestRootSigUnshrinkableFallsToAttempt2() {
    RsApi& api = GetRsApi();
    if (!api.ok) return;
    // 30 params de 2 DW (no encogibles): intento 1 gfx 60+12=72/68 > 64;
    // intento 2 sin MESH: gfx 40+12=52 full; compute 40+12=52.
    std::vector<D3D12_ROOT_PARAMETER1> params;
    for (UINT r = 0; r < 10u; ++r) params.push_back(ConstParam(r, 2, D3D12_SHADER_VISIBILITY_MESH));
    for (UINT r = 10; r < 20u; ++r) params.push_back(ConstParam(r, 2, D3D12_SHADER_VISIBILITY_PIXEL));
    for (UINT r = 20; r < 30u; ++r) params.push_back(ConstParam(r, 2, D3D12_SHADER_VISIBILITY_ALL));
    std::vector<uint8_t> blob;
    Check(SerializeRs(api, params.data(), static_cast<UINT>(params.size()), nullptr, 0, 0, blob),
          "nofit: serializa RS");
    RootSigRewrite rw;
    Check(BuildRootSignatureVariants(blob.data(), blob.size(), rw, false),
          "nofit: variantes construidas via intento 2 sin MESH");
    Check(rw.offIsCbv == false, "nofit: full mode");
    Check(rw.gfxCbvShrink.empty(), "nofit: sin shrink (ningun candidato >2 DW)");
    std::vector<int32_t> expectGfx(30);
    for (size_t i = 0; i < 30; ++i) {
        expectGfx[i] = (i < 10u) ? -1 : static_cast<int32_t>(i - 10u);
    }
    Check(rw.gfxParamMap == expectGfx, "nofit: gfxParamMap sin MESH");
    std::vector<int32_t> expectCompute(30);
    for (size_t i = 0; i < 30; ++i) {
        if (i >= 10u && i < 20u) {
            expectCompute[i] = -1;
        } else if (i < 10u) {
            expectCompute[i] = static_cast<int32_t>(i);
        } else {
            expectCompute[i] = static_cast<int32_t>(i - 10u);
        }
    }
    Check(rw.computeParamMap == expectCompute, "nofit: computeParamMap conserva MESH+ALL");
    InspectedRs g, c;
    Check(InspectRs(api, rw.gfxBlob, g) && InspectRs(api, rw.computeBlob, c), "nofit: blobs deserializables");
    Check(g.cost == 52u && c.cost == 52u, "nofit: costes 52/52");
    Check(g.paramRegs.size() >= 20u && g.paramRegs[0] == 10u && g.paramRegs[19] == 29u,
          "nofit: gfx regs PIXEL(10..19)+ALL(20..29)");
    Check(c.paramRegs.size() >= 20u && c.paramRegs[0] == 0u && c.paramRegs[10] == 20u &&
              c.paramRegs[19] == 29u,
          "nofit: compute regs MESH(0..9)+ALL(20..29)");
}

// ---------------------------------------------------------------------------
// PlanShrinkConstPayloads / FillShrinkConstSlot / BindRootArgsImpl
// ---------------------------------------------------------------------------
void TestPlanShrinkConstPayloads() {
    mh::track::BindState bs;
    bs.args.resize(6);
    bs.args[0].kind = mh::track::RootArg::Consts;
    bs.args[0].consts = {11u, 22u, 33u};
    bs.args[1].kind = mh::track::RootArg::Cbv;
    bs.args[1].value = 0xABC000ull;
    bs.args[2].kind = mh::track::RootArg::Consts;  // vacio: no requiere slot
    bs.args[3].kind = mh::track::RootArg::None;
    bs.args[4].kind = mh::track::RootArg::Srv;
    bs.args[4].value = 0x7000ull;
    bs.args[5].kind = mh::track::RootArg::Consts;
    bs.args[5].consts = {7u};

    const std::vector<int32_t> map = {0, -1, 2, 3, 4, 5};
    const std::vector<std::pair<uint32_t, uint32_t>> shrink = {
        {0u, 20u}, {1u, 2u}, {2u, 4u}, {3u, 20u}, {4u, 20u}, {5u, 3u}, {99u, 8u}};
    const std::vector<ShrinkConstPayload> payloads = PlanShrinkConstPayloads(bs, map, shrink);
    Check(payloads.size() == 2u, "plan: solo Consts no vacio mapeado >=0");
    if (payloads.size() == 2u) {
        Check(payloads[0].gfxIdx == 0u && payloads[0].origIdx == 0u && payloads[0].numDwords == 20u,
              "plan: payload 0 (gfx 0, orig 0, 20 DW)");
        Check(payloads[1].gfxIdx == 5u && payloads[1].origIdx == 5u && payloads[1].numDwords == 3u,
              "plan: payload 1 (gfx 5, orig 5, 3 DW)");
    }
    // Sin shrink -> vacio.
    Check(PlanShrinkConstPayloads(bs, map, {}).empty(), "plan: shrink vacio -> vacio");
    // mapa negativo excluye aunque haya Consts.
    const std::vector<int32_t> mapNeg = {-1, 1, -1, 3, 4, -1};
    Check(PlanShrinkConstPayloads(bs, mapNeg, shrink).empty(), "plan: mapa negativo excluye");
}

void TestFillShrinkConstSlot() {
    uint32_t dst[65];
    for (uint32_t& v : dst) v = 0xDEADBEEFu;
    const uint32_t vals[3] = {1u, 2u, 3u};
    FillShrinkConstSlot(dst, vals, 3u, 8u);
    bool ok = true;
    for (size_t i = 0; i < 8u; ++i) {
        const uint32_t expect = (i < 3u) ? vals[i] : 0u;
        if (dst[i] != expect) ok = false;
    }
    Check(ok, "fill: copia vals y rellena ceros hasta numDwords");
    Check(dst[8] == 0xDEADBEEFu, "fill: no escribe mas alla de numDwords");
    // Sin vals: todo ceros (no toca mas alla de numDwords).
    dst[4] = 0xCAFEBABEu;
    FillShrinkConstSlot(dst, nullptr, 0u, 4u);
    Check(dst[0] == 0u && dst[1] == 0u && dst[2] == 0u && dst[3] == 0u && dst[4] == 0xCAFEBABEu,
          "fill: vals nulo -> ceros");
    // numDwords > 64 se limita al slot de 256 B (64 dwords).
    for (uint32_t& v : dst) v = 0xAAAAAAAAu;
    const uint32_t big[2] = {5u, 6u};
    FillShrinkConstSlot(dst, big, 2u, 100u);
    Check(dst[0] == 5u && dst[1] == 6u && dst[2] == 0u && dst[63] == 0u && dst[64] == 0xAAAAAAAAu,
          "fill: cap 64 dwords y resto intacto");
    // numDwords 0 no toca.
    FillShrinkConstSlot(dst, big, 2u, 0u);
    Check(dst[0] == 5u && dst[64] == 0xAAAAAAAAu, "fill: numDwords 0 no modifica");
    // dst nulo no crashea.
    FillShrinkConstSlot(nullptr, big, 2u, 4u);
}

// Grabador global de llamadas para BindRootArgsImplForTest (callbacks sin contexto).
struct BindCall {
    enum Kind { Table, Consts, Cbv, Srv, Uav };
    bool graphics = false;
    Kind kind = Table;
    UINT idx = 0;
    uint64_t va = 0;
    std::vector<uint32_t> consts;
    UINT offset = 0;
    UINT num = 0;
};

std::vector<BindCall> g_bindCalls;

void RecTable(ID3D12GraphicsCommandList*, bool graphics, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    g_bindCalls.push_back(BindCall{graphics, BindCall::Table, idx, h.ptr, {}, 0, 0});
}
void RecConsts(ID3D12GraphicsCommandList*, bool graphics, UINT idx, UINT num, const void* data, UINT off) {
    BindCall c{graphics, BindCall::Consts, idx, 0, {}, off, num};
    if (data && num) {
        const uint32_t* p = static_cast<const uint32_t*>(data);
        c.consts.assign(p, p + num);
    }
    g_bindCalls.push_back(std::move(c));
}
void RecCbv(ID3D12GraphicsCommandList*, bool graphics, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    g_bindCalls.push_back(BindCall{graphics, BindCall::Cbv, idx, va, {}, 0, 0});
}
void RecSrv(ID3D12GraphicsCommandList*, bool graphics, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    g_bindCalls.push_back(BindCall{graphics, BindCall::Srv, idx, va, {}, 0, 0});
}
void RecUav(ID3D12GraphicsCommandList*, bool graphics, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    g_bindCalls.push_back(BindCall{graphics, BindCall::Uav, idx, va, {}, 0, 0});
}

EmuClOps MakeRecordingOps() {
    EmuClOps ops{};
    ops.setGraphicsRootDescriptorTable = [](ID3D12GraphicsCommandList* cl, UINT idx,
                                            D3D12_GPU_DESCRIPTOR_HANDLE h) { RecTable(cl, true, idx, h); };
    ops.setComputeRootDescriptorTable = [](ID3D12GraphicsCommandList* cl, UINT idx,
                                           D3D12_GPU_DESCRIPTOR_HANDLE h) { RecTable(cl, false, idx, h); };
    ops.setGraphicsRoot32BitConstants = [](ID3D12GraphicsCommandList* cl, UINT idx, UINT num, const void* data,
                                            UINT off) { RecConsts(cl, true, idx, num, data, off); };
    ops.setComputeRoot32BitConstants = [](ID3D12GraphicsCommandList* cl, UINT idx, UINT num, const void* data,
                                           UINT off) { RecConsts(cl, false, idx, num, data, off); };
    ops.setGraphicsRootConstantBufferView = [](ID3D12GraphicsCommandList* cl, UINT idx,
                                               D3D12_GPU_VIRTUAL_ADDRESS va) { RecCbv(cl, true, idx, va); };
    ops.setComputeRootConstantBufferView = [](ID3D12GraphicsCommandList* cl, UINT idx,
                                              D3D12_GPU_VIRTUAL_ADDRESS va) { RecCbv(cl, false, idx, va); };
    ops.setGraphicsRootShaderResourceView = [](ID3D12GraphicsCommandList* cl, UINT idx,
                                               D3D12_GPU_VIRTUAL_ADDRESS va) { RecSrv(cl, true, idx, va); };
    ops.setComputeRootShaderResourceView = [](ID3D12GraphicsCommandList* cl, UINT idx,
                                              D3D12_GPU_VIRTUAL_ADDRESS va) { RecSrv(cl, false, idx, va); };
    ops.setGraphicsRootUnorderedAccessView = [](ID3D12GraphicsCommandList* cl, UINT idx,
                                                D3D12_GPU_VIRTUAL_ADDRESS va) { RecUav(cl, true, idx, va); };
    ops.setComputeRootUnorderedAccessView = [](ID3D12GraphicsCommandList* cl, UINT idx,
                                               D3D12_GPU_VIRTUAL_ADDRESS va) { RecUav(cl, false, idx, va); };
    return ops;
}

mh::track::BindState MakeBindFixture() {
    mh::track::BindState bs;
    bs.args.resize(7);
    bs.args[0].kind = mh::track::RootArg::Consts;
    bs.args[0].consts = {0xAAu, 0xBBu, 0xCCu, 0xDDu};
    bs.args[1].kind = mh::track::RootArg::Cbv;
    bs.args[1].value = 0x1122334455667788ull;
    bs.args[2].kind = mh::track::RootArg::Consts;
    bs.args[2].consts = {1u, 2u};
    bs.args[3].kind = mh::track::RootArg::Table;
    bs.args[3].value = 0x9000ull;
    bs.args[4].kind = mh::track::RootArg::Srv;
    bs.args[4].value = 0x7000ull;
    bs.args[5].kind = mh::track::RootArg::Uav;
    bs.args[5].value = 0x8000ull;
    bs.args[6].kind = mh::track::RootArg::None;
    return bs;
}

void TestBindRootArgsShrink() {
    EmuClOps ops = MakeRecordingOps();
    ID3D12GraphicsCommandList* dummyCl = reinterpret_cast<ID3D12GraphicsCommandList*>(static_cast<uintptr_t>(0x1234));
    const std::vector<int32_t> map = {0, 1, 2, 3, 4, 5, 6};
    const std::vector<std::pair<uint32_t, uint32_t>> shrink = {{0u, 4u}, {1u, 2u}};
    const uint64_t slotVa = 0x100000000ull;  // 256B-aligned
    Check((slotVa & 0xFFull) == 0ull, "bind: VA de slot alineada a 256 B");
    const std::vector<std::pair<UINT, uint64_t>> shrinkVas = {{0u, slotVa}};
    const mh::track::BindState bs = MakeBindFixture();

    // 1) Camino GFX con shrink: Consts->CBV (VA del slot), Cbv->VA directo,
    //    resto normal; None no emite; sin 32BitConstants para el indice 0.
    g_bindCalls.clear();
    BindRootArgsImplForTest(dummyCl, ops, bs, true, &map, &shrink, &shrinkVas);
    Check(g_bindCalls.size() == 6u, "bind: 6 llamadas (idx 0..5, idx 6 None omitido)");
    bool ok0 = false, ok1 = false, ok2 = false, ok3 = false, ok4 = false, ok5 = false;
    bool noConst0 = true;
    for (const BindCall& c : g_bindCalls) {
        Check(c.graphics, "bind: todas graphics=true");
        if (c.idx == 0) {
            ok0 = c.kind == BindCall::Cbv && c.va == slotVa;
            if (c.kind == BindCall::Consts) noConst0 = false;
        } else if (c.idx == 1) {
            ok1 = c.kind == BindCall::Cbv && c.va == 0x1122334455667788ull;
        } else if (c.idx == 2) {
            ok2 = c.kind == BindCall::Consts && c.consts == std::vector<uint32_t>{1u, 2u} && c.offset == 0u;
        } else if (c.idx == 3) {
            ok3 = c.kind == BindCall::Table && c.va == 0x9000ull;
        } else if (c.idx == 4) {
            ok4 = c.kind == BindCall::Srv && c.va == 0x7000ull;
        } else if (c.idx == 5) {
            ok5 = c.kind == BindCall::Uav && c.va == 0x8000ull;
        }
    }
    Check(ok0 && noConst0, "bind: idx0 Consts encogido -> SetGraphicsRootConstantBufferView(slot VA)");
    Check(ok1, "bind: idx1 Cbv encogido -> SetGraphicsRootConstantBufferView(VA directo)");
    Check(ok2, "bind: idx2 Consts no encogido -> SetGraphicsRoot32BitConstants");
    Check(ok3 && ok4 && ok5, "bind: idx3/4/5 table/srv/uav normales");

    // 2) Consts encogido sin VA en shrinkVas: no cae a root constants ni emite.
    g_bindCalls.clear();
    const std::vector<std::pair<UINT, uint64_t>> emptyVas;
    BindRootArgsImplForTest(dummyCl, ops, bs, true, &map, &shrink, &emptyVas);
    bool idx0Emitted = false, const0Emitted = false;
    for (const BindCall& c : g_bindCalls) {
        if (c.idx == 0) {
            idx0Emitted = true;
            if (c.kind == BindCall::Consts) const0Emitted = true;
        }
    }
    Check(!idx0Emitted && !const0Emitted, "bind: Consts encogido sin VA no emite binding");
    Check(g_bindCalls.size() == 5u, "bind: sin VA 5 llamadas (idx1..5)");

    // 3) Camino host/sin shrink (shrink=nullptr): nunca convierte a CBV.
    g_bindCalls.clear();
    BindRootArgsImplForTest(dummyCl, ops, bs, true, &map, nullptr, nullptr);
    bool hostConst0 = false, hostConst1 = false, hostNoCbv0 = true;
    for (const BindCall& c : g_bindCalls) {
        if (c.idx == 0) {
            hostConst0 = c.kind == BindCall::Consts && c.consts == std::vector<uint32_t>{0xAAu, 0xBBu, 0xCCu, 0xDDu};
            if (c.kind == BindCall::Cbv) hostNoCbv0 = false;
        } else if (c.idx == 1) {
            hostConst1 = c.kind == BindCall::Cbv && c.va == 0x1122334455667788ull;
        }
    }
    Check(hostConst0 && hostConst1 && hostNoCbv0, "bind: host sin shrink no convierte (consts/CBV normales)");

    // 4) Camino compute (graphics=false) con shrink: no convierte a CBV gfx.
    g_bindCalls.clear();
    BindRootArgsImplForTest(dummyCl, ops, bs, false, &map, &shrink, &shrinkVas);
    bool cmpConst0 = false, cmpCbv1 = false, noGfxCalls = true;
    for (const BindCall& c : g_bindCalls) {
        if (c.graphics) noGfxCalls = false;
        if (c.idx == 0) {
            cmpConst0 = c.kind == BindCall::Consts && c.consts == std::vector<uint32_t>{0xAAu, 0xBBu, 0xCCu, 0xDDu};
        } else if (c.idx == 1) {
            cmpCbv1 = c.kind == BindCall::Cbv && c.va == 0x1122334455667788ull;
        }
    }
    Check(cmpConst0 && cmpCbv1 && noGfxCalls,
          "bind: compute (graphics=false) ignora shrink y usa setters compute");

    // 5) Mapa con -1: parametro excluido.
    g_bindCalls.clear();
    const std::vector<int32_t> mapSkip = {0, -1, 2, 3, 4, 5, -1};
    BindRootArgsImplForTest(dummyCl, ops, bs, true, &mapSkip, &shrink, &shrinkVas);
    bool idx1Emitted = false, idx6Emitted = false;
    for (const BindCall& c : g_bindCalls) {
        if (c.idx == 1) idx1Emitted = true;
        if (c.idx == 6) idx6Emitted = true;
    }
    Check(!idx1Emitted && !idx6Emitted, "bind: mapa -1 excluye parametro");

    // 6) Camino host (sin cache delta): bindings repetidos re-emiten todo.
    g_bindCalls.clear();
    BindRootArgsImplForTest(dummyCl, ops, bs, true, &map, nullptr, nullptr);
    BindRootArgsImplForTest(dummyCl, ops, bs, true, &map, nullptr, nullptr);
    Check(g_bindCalls.size() == 12u,
          "bind: host sin cache delta re-emite 6 args en cada llamada (12 total)");
}

// ---------------------------------------------------------------------------
// SANITIZED_PS_AUX_MIX y sanitizacion SV_Barycentrics
// ---------------------------------------------------------------------------
void TestAuxMix() {
    Check(kSanitizedPsAuxMix == 0x9E3779B97F4A7C15ull, "mix: constante SANITIZED_PS_AUX_MIX");
    const uint64_t base = 0x0123456789ABCDEFull;
    Check(MixGfxAuxHash(base, false) == base, "mix: sin sanitizar no cambia");
    Check(MixGfxAuxHash(base, true) == (base ^ 0x9E3779B97F4A7C15ull), "mix: sanitizado XOR exacto");
    Check(MixGfxAuxHash(0ull, true) == 0x9E3779B97F4A7C15ull, "mix: 0 -> constante");
    Check(MixGfxAuxHash(base, true) != base, "mix: sanitizado difiere de original");
    Check(MixGfxAuxHash(base ^ 0x9E3779B97F4A7C15ull, true) == base, "mix: involucion XOR");

    // La cache negativa de variantes PSO usa aux_hash como clave: el mix
    // garantiza que un fallo con PS sanitizada no invalida la PS original.
    ID3D12Device* dev = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x1093));
    const uint64_t origAux = base;
    const uint64_t sanAux = MixGfxAuxHash(base, true);
    MarkPsoVariantFailed(dev, 0x7109ull, 2u, sanAux);
    Check(IsPsoVariantFailed(dev, 0x7109ull, 2u, sanAux),
          "mix: fallo cacheado bajo aux sanitizado");
    Check(!IsPsoVariantFailed(dev, 0x7109ull, 2u, origAux),
          "mix: fallo sanitizado no colisiona con aux original");
}

void TestPsBarycentricsSanitize() {
    // Override por dispositivo (punteros ficticios: con cache override no se
    // llama al driver).
    ID3D12Device* devUnsupported = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x1091));
    ID3D12Device* devSupported = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x1092));
    ResetPsBarycentricsCacheForTest();
    SetDeviceBarycentricsOverrideForTest(devUnsupported, 0);
    SetDeviceBarycentricsOverrideForTest(devSupported, 1);
    Check(!DeviceBarycentricsSupported(devUnsupported), "bary: override 0 -> false");
    Check(DeviceBarycentricsSupported(devSupported), "bary: override 1 -> true");
    SetDeviceBarycentricsOverrideForTest(devUnsupported, 1);
    Check(DeviceBarycentricsSupported(devUnsupported), "bary: override reemplaza cache (1)");
    SetDeviceBarycentricsOverrideForTest(devUnsupported, 0);
    Check(!DeviceBarycentricsSupported(devUnsupported), "bary: override reemplaza cache (0)");
    Check(!DeviceBarycentricsSupported(nullptr), "bary: dev null -> false");

    Check(SanitizePsForDevice(devUnsupported, std::vector<uint8_t>{}) == nullptr,
          "bary: PS vacio -> nullptr");

    SetDeviceBarycentricsOverrideForTest(devSupported, 1);
    SetDeviceBarycentricsOverrideForTest(devUnsupported, 0);

#if defined(MESH_HYBRID_TEST_WITH_DXIL) && defined(MESH_HYBRID_WITH_DXC)
    auto Contains = [](const std::string& hay, const char* needle) {
        return hay.find(needle) != std::string::npos;
    };
    auto LooksLikeDxcUnavailable = [&Contains](const std::string& err) {
        return Contains(err, "dxcompiler.dll unavailable") || Contains(err, "no dxcompiler.dll") ||
               Contains(err, "exception loading dxcompiler.dll");
    };
    static const char* kPsUnused = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 bary : SV_Barycentrics; };
float4 main(PSIn i) : SV_Target { return float4(1, 0, 0, 1); }
)HLSL";
    static const char* kPsUsed = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 bary : SV_Barycentrics; };
float4 main(PSIn i) : SV_Target { return float4(i.bary, 1); }
)HLSL";
    static const char* kPsPlain = R"HLSL(
float4 main(float4 pos : SV_Position) : SV_Target { return float4(0, 1, 0, 1); }
)HLSL";

    std::vector<uint8_t> unusedBlob;
    std::string err;
    std::int32_t hr = mh::dxil::dxc::CompileHlsl(kPsUnused, L"ps_6_6", &unusedBlob, &err);
    if (hr != 0) {
        if (LooksLikeDxcUnavailable(err)) {
            std::printf("test_v0109_block1: SKIP PS barycentrics dxc (%s)\n", err.c_str());
            return;
        }
        CheckS(false, "bary: DXC compile PS unused: " + err);
        return;
    }
    std::vector<uint8_t> usedBlob;
    err.clear();
    hr = mh::dxil::dxc::CompileHlsl(kPsUsed, L"ps_6_6", &usedBlob, &err);
    CheckS(hr == 0 && !usedBlob.empty(), "bary: DXC compile PS used");
    std::vector<uint8_t> plainBlob;
    err.clear();
    hr = mh::dxil::dxc::CompileHlsl(kPsPlain, L"ps_6_0", &plainBlob, &err);
    CheckS(hr == 0 && !plainBlob.empty(), "bary: DXC compile PS plain");

    Check(mh::dxil::DxbcRequiresBarycentrics(unusedBlob), "bary: PS unused requiere barycentrics");
    Check(mh::dxil::DxbcRequiresBarycentrics(usedBlob), "bary: PS used requiere barycentrics");

    // Device con soporte: nunca sanitiza aunque el PS lo declare.
    Check(SanitizePsForDevice(devSupported, unusedBlob) == nullptr,
          "bary: device soportado no sanitiza");

    // Device sin soporte: PS unused se sanitiza, cachea por fast_hash64 y
    // devuelve el mismo objeto cacheado en llamadas siguientes.
    SetDeviceBarycentricsOverrideForTest(devUnsupported, 0);
    auto san1 = SanitizePsForDevice(devUnsupported, unusedBlob);
    Check(san1 != nullptr, "bary: PS unused sanitizado (dev sin soporte)");
    if (san1) {
        Check(!san1->empty(), "bary: bytes sanitizados no vacios");
        Check(!mh::dxil::DxbcRequiresBarycentrics(*san1), "bary: sanitizado ya no requiere barycentrics");
        Check(*san1 != unusedBlob, "bary: sanitizado difiere del original");
        const std::vector<uint8_t> copy = unusedBlob;
        auto san2 = SanitizePsForDevice(devUnsupported, copy);
        Check(san2 != nullptr && *san2 == *san1, "bary: cache hit por fast_hash64(PS original)");
        Check(san2.get() == san1.get(), "bary: cache devuelve la misma instancia");
        // Entrada ya sanitizada -> no requiere barycentrics -> nullptr.
        Check(SanitizePsForDevice(devUnsupported, *san1) == nullptr,
              "bary: PS ya sanitizado -> nullptr");
    }
    // Reset de cache: vuelve a sanitizar (sin crash).
    ResetPsBarycentricsCacheForTest();
    auto san3 = SanitizePsForDevice(devUnsupported, unusedBlob);
    Check(san3 != nullptr && san1 && *san3 == *san1, "bary: tras reset re-sanitiza igual");

    // PS Used: nunca se sanitiza; no se cachea como exito (nullptr siempre).
    if (!usedBlob.empty()) {
        ResetPsBarycentricsCacheForTest();
        Check(SanitizePsForDevice(devUnsupported, usedBlob) == nullptr, "bary: PS used -> nullptr");
        Check(SanitizePsForDevice(devUnsupported, usedBlob) == nullptr,
              "bary: PS used segunda llamada -> nullptr");
    }
    // PS sin SV_Barycentrics: no aplica.
    if (!plainBlob.empty()) {
        Check(!mh::dxil::DxbcRequiresBarycentrics(plainBlob), "bary: PS plain no requiere");
        Check(SanitizePsForDevice(devUnsupported, plainBlob) == nullptr,
              "bary: PS plain -> nullptr");
    }
#else
    std::printf("test_v0109_block1: SKIP PS barycentrics dxc (sin MESH_HYBRID_WITH_DXC)\n");
#endif

    ResetPsBarycentricsCacheForTest();
    // Limpia overrides sin consultar al driver (no volver a llamar con estos).
    SetDeviceBarycentricsOverrideForTest(devUnsupported, 0);
    SetDeviceBarycentricsOverrideForTest(devSupported, 0);
}

}  // namespace

int test_v0109_block1_main() {
    g_failures = 0;
    TestRootSigReal63Dw();
    TestRootSigShrinkOrderTieAndCompact();
    TestRootSigUnshrinkableFallsToAttempt2();
    TestPlanShrinkConstPayloads();
    TestFillShrinkConstSlot();
    TestBindRootArgsShrink();
    TestAuxMix();
    TestPsBarycentricsSanitize();
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_v0109_block1\n", g_failures);
        return 1;
    }
    std::printf("test_v0109_block1: OK\n");
    return 0;
}
