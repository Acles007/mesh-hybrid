// Pruebas unitarias v0.10.10..v0.10.16 de mesh_dxil (paridad Rust):
//  - ps_sanitize: reindexado de ids, rewrite de loadInput/eval*, metadata
//    compartida y rechazo fail-closed (Used).
//  - VsModeBlocker / CountsCanExceedPrims / ShouldPreferDirectR16WithMode.
//  - Fail-closed de outputs per-primitive != SV_CullPrimitive sin
//    storePrimitiveOutput (FALLBACK y FAST) y aceptacion de SV_CullPrimitive.
//  - IsSystemGeneratedPsInput ASCII case-insensitive.
//  - AlignVsOutputSignature (registros PS, extras, CRLF byte a byte).
//  - Layout compacto 48 MiB / K_EMU_VS_PARAMS_OFFSET y guards IR puros.
//  - Paridad efectiva de bundles (directorio <layout16>/_np, legacy, flags
//    desconocidos, CRC manipulado, FallbackBundleExpectation).
//  - Conversion end-to-end con DXC real (bajo #ifdef, SKIP si no hay DXC).
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "../../src/dxil/dxil_converter.h"
#include "../../src/dxil/llvm_ir.h"
#include "../../src/dxil/ps_sanitize.h"

#ifdef MESH_HYBRID_TEST_WITH_DXIL
#include "../../src/dxil/dxc_com.h"
#endif

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v01016_dxil: %s\n", what);
        ++g_failures;
    }
}

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

std::string ReplaceOnce(std::string s, const std::string& from, const std::string& to) {
    const size_t pos = s.find(from);
    if (pos != std::string::npos) s.replace(pos, from.size(), to);
    return s;
}

std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

size_t CountOf(const std::string& haystack, const std::string& needle) {
    size_t n = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++n;
        pos += needle.size();
    }
    return n;
}

template <class Fn>
bool ThrowsIr(Fn fn, std::string* msg = nullptr) {
    try {
        fn();
    } catch (const std::exception& e) {
        if (msg) *msg = e.what();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Fixtures LL minimos (inspirados en los tests de ir.rs / convert_ms.rs)
// ---------------------------------------------------------------------------

const char* kMsPlain = R"IR(target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"
%dx.types.Handle = type { i8* }
define void @main() {
  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)
  call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 0, float 1.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 1, float 2.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 2, float 3.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 3, float 1.0, i32 %tid)
  call void @dx.op.emitIndices(i32 169, i32 %tid, i32 0, i32 1, i32 2)
  ret void
}
declare i32 @dx.op.threadIdInGroup.i32(i32, i32)
declare void @dx.op.setMeshOutputCounts(i32, i32, i32)
declare void @dx.op.storeVertexOutput.f32(i32, i32, i32, i8, float, i32)
declare void @dx.op.emitIndices(i32, i32, i32, i32, i32)
!dx.shaderModel = !{!0}
!dx.entryPoints = !{!1}
!0 = !{!"ms", i32 6, i32 6}
!1 = !{void ()* @main, !"main", !2, null, !4}
!2 = !{null, !3, null}
!3 = !{!5}
!5 = !{i32 0, !"SV_Position", i8 9, i8 3, !7, i8 0, i32 1, i8 4, i32 0, i8 0, null}
!4 = !{i32 0, i64 0, i32 9, !6}
!6 = !{!8, i32 64, i32 126, i32 2, i32 0}
!7 = !{i32 0}
!8 = !{i32 128, i32 1, i32 1}
)IR";

void TestVsModeBlockerAndCounts() {
    using namespace mh::dxil::ir;
    Check(!VsModeBlocker(kMsPlain).has_value(), "vs_mode_blocker: MS plano no bloquea");

    {
        const std::string wave = ReplaceOnce(
            kMsPlain,
            "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n",
            "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n"
            "  %w = call i32 @dx.op.waveReadLaneFirst.i32(i32 118, i32 %tid)\n");
        const auto b = VsModeBlocker(wave);
        Check(b.has_value() && Contains(*b, "barrier or wave/quad op"),
              "vs_mode_blocker: wave bloquea");
    }
    {
        const std::string quad = ReplaceOnce(
            kMsPlain,
            "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n",
            "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n"
            "  %q = call i32 @dx.op.quadReadAcrossX.i32(i32 78, i32 %tid)\n");
        const auto b = VsModeBlocker(quad);
        Check(b.has_value() && Contains(*b, "barrier or wave/quad op"),
              "vs_mode_blocker: quad bloquea");
    }
    {
        const std::string barrier = ReplaceOnce(
            kMsPlain,
            "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n",
            "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n"
            "  call void @dx.op.barrier(i32 80, i32 3)\n");
        const auto b = VsModeBlocker(barrier);
        Check(b.has_value() && Contains(*b, "barrier or wave/quad op"),
              "vs_mode_blocker: barrier bloquea");
    }
    {
        const std::string gs = ReplaceOnce(
            kMsPlain, "define void @main() {",
            "@emu.gs = external addrspace(3) global [16 x i32]\ndefine void @main() {");
        const auto b = VsModeBlocker(gs);
        Check(b.has_value() && Contains(*b, "groupshared"), "vs_mode_blocker: groupshared bloquea");
    }
    {
        const std::string dynCounts = ReplaceOnce(
            kMsPlain, "call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)",
            "call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 %tid)");
        Check(!CountsCanExceedPrims(kMsPlain, 126, 126), "counts: literal 126 <= 126 no excede");
        Check(CountsCanExceedPrims(kMsPlain, 125, 126), "counts: literal 126 > bound 125 excede");
        Check(!CountsCanExceedPrims(kMsPlain, 126, 126),
              "counts: literal 126 == max no excede");
        Check(!CountsCanExceedPrims(dynCounts, 126, 126), "counts: dinamico con bound==declared no excede");
        Check(CountsCanExceedPrims(dynCounts, 125, 126), "counts: dinamico con bound<declared excede");
        const std::string over = ReplaceOnce(
            kMsPlain, "i32 64, i32 126)", "i32 64, i32 127)");
        Check(CountsCanExceedPrims(over, 126, 126), "counts: literal 127 > 126 excede");
        const std::string under = ReplaceOnce(
            kMsPlain, "i32 64, i32 126)", "i32 64, i32 100)");
        Check(!CountsCanExceedPrims(under, 126, 126), "counts: literal 100 <= 126 no excede");
    }
}

void TestPerPrimitiveFailClosed() {
    using namespace mh::dxil::ir;
    std::string other = ReplaceOnce(
        kMsPlain, "!2 = !{null, !3, null}", "!2 = !{null, !3, !11}");
    other +=
        "!11 = !{!12}\n"
        "!12 = !{i32 0, !\"TEXCOORD\", i8 1, i8 30, !7, i8 1, i32 1, i8 1, i32 -1, i8 -1, null}\n";
    Check(!Contains(other, "storePrimitiveOutput"), "fingerprint sin storePrimitiveOutput");

    {
        std::string msg;
        const bool threw = ThrowsIr(
            [&]() { (void)ConvertMs(other, nullptr, false, 0, true, false, 4); }, &msg);
        Check(threw && Contains(msg, "per-primitive outputs other than SV_CullPrimitive unsupported"),
              "per-primitive != cull rechazado en FALLBACK sin storePrimitiveOutput");
    }
    {
        std::string msg;
        const bool threw = ThrowsIr(
            [&]() { (void)ConvertMs(other, nullptr, true, 0, false, false, 2); }, &msg);
        Check(threw && Contains(msg, "per-primitive outputs other than SV_CullPrimitive unsupported"),
              "per-primitive != cull rechazado en FAST R16 direct sin storePrimitiveOutput");
    }
    {
        std::string msg;
        const bool threw = ThrowsIr(
            [&]() { (void)ConvertMsToVs(other, false); }, &msg);
        Check(threw && Contains(msg, "per-primitive outputs other than SV_CullPrimitive unsupported"),
              "per-primitive != cull rechazado en VS mode");
    }
    {
        std::string cull = ReplaceOnce(other, "!\"TEXCOORD\"", "!\"SV_CullPrimitive\"");
        bool ok = true;
        try {
            const MsConvertResult fb = ConvertMs(cull, nullptr, false, 0, true, false, 4);
            Check(!Contains(fb.ll, "storePrimitiveOutput"), "SV_CullPrimitive fallback sin store");
            const MsConvertResult fa = ConvertMs(cull, nullptr, true, 0, false, false, 2);
            Check(!Contains(fa.ll, "storePrimitiveOutput"), "SV_CullPrimitive fast sin store");
        } catch (const std::exception& e) {
            ok = false;
            std::fprintf(stderr, "FAIL v01016_dxil: SV_CullPrimitive aceptado: %s\n", e.what());
            ++g_failures;
        }
        Check(ok, "SV_CullPrimitive sin storePrimitiveOutput aceptado");
    }
}

void TestSystemGeneratedPsInputCaseInsensitive() {
    using namespace mh::dxil::ir;
    Check(IsSystemGeneratedPsInput("SV_IsFrontFace"), "sysgen SV_IsFrontFace");
    Check(IsSystemGeneratedPsInput("sv_isfrontface"), "sysgen sv_isfrontface");
    Check(IsSystemGeneratedPsInput("Sv_IsFrOnTfAcE"), "sysgen Sv_IsFrOnTfAcE");
    Check(IsSystemGeneratedPsInput("SV_PrimitiveID"), "sysgen SV_PrimitiveID");
    Check(IsSystemGeneratedPsInput("sv_shadingrate"), "sysgen sv_shadingrate");
    Check(!IsSystemGeneratedPsInput("SV_Position"), "sysgen SV_Position false");
    Check(!IsSystemGeneratedPsInput("sv_position"), "sysgen sv_position false");
    Check(!IsSystemGeneratedPsInput("TEXCOORD"), "sysgen TEXCOORD false");
    Check(!IsSystemGeneratedPsInput(""), "sysgen vacio false");
}

// ---------------------------------------------------------------------------
// AlignVsOutputSignature
// ---------------------------------------------------------------------------

struct OutEl {
    const char* name;
    long long sem;
    long long rows;
    long long cols;
    long long start_row;
    long long start_col;
};

OutEl Out(const char* name, long long sem, long long rows, long long cols,
          long long sr, long long sc) {
    return {name, sem, rows, cols, sr, sc};
}

std::string BuildVsLl(const std::vector<OutEl>& outs) {
    std::string s =
        "%struct = type { i32 }\n"
        "define void @main() {\n"
        "  ret void\n"
        "}\n"
        "!dx.shaderModel = !{!3}\n"
        "!dx.entryPoints = !{!5}\n"
        "!3 = !{!\"vs\", i32 6, i32 6}\n"
        "!5 = !{void ()* @main, !\"main\", !6, null, !14}\n"
        "!6 = !{!20, !7, null}\n"
        "!20 = !{!21}\n"
        "!21 = !{i32 0, !\"SV_Position\", i8 9, i8 3, !50, i8 2, i32 1, i8 4, i32 0, i8 0, !80}\n"
        "!50 = !{i32 0}\n";
    std::vector<std::string> refs;
    for (size_t i = 0; i < outs.size(); ++i) {
        const long long elemMd = 30 + static_cast<long long>(i);
        const long long semMd = 60 + static_cast<long long>(i);
        const OutEl& o = outs[i];
        s += "!" + std::to_string(elemMd) + " = !{i32 " + std::to_string(i) + ", !\"" + o.name +
             "\", i8 9, i8 5, !" + std::to_string(semMd) + ", i8 2, i32 " +
             std::to_string(o.rows) + ", i8 " + std::to_string(o.cols) + ", i32 " +
             std::to_string(o.start_row) + ", i8 " + std::to_string(o.start_col) + ", !80}\n";
        s += "!" + std::to_string(semMd) + " = !{i32 " + std::to_string(o.sem) + "}\n";
        refs.push_back("!" + std::to_string(elemMd));
    }
    std::string refsJoined;
    for (size_t i = 0; i < refs.size(); ++i) {
        if (i) refsJoined += ", ";
        refsJoined += refs[i];
    }
    s += "!7 = !{" + refsJoined + "}\n";
    s += "!14 = !{i32 0, i64 0}\n";
    s += "!80 = !{i32 3, i32 15}\n";
    return s;
}

mh::dxil::ir::SigElem PsIn(const char* name, long long sem, long long rows, long long cols,
                           long long sr, long long sc) {
    mh::dxil::ir::SigElem e;
    e.id = 0;
    e.name = name;
    e.comp = 9;
    e.sem_idx = {sem};
    e.kind = 5;
    e.interp = 2;
    e.rows = rows;
    e.cols = cols;
    e.start_row = sr;
    e.start_col = sc;
    return e;
}

void TestAlignVsOutputSignature() {
    using namespace mh::dxil::ir;
    const std::vector<SigElem> ps = {PsIn("TEXCOORD0", 0, 1, 4, 0, 0),
                                     PsIn("TEXCOORD9", 9, 1, 4, 6, 3)};
    const std::string vs = BuildVsLl({Out("TEXCOORD0", 0, 1, 4, 0, 0),
                                      Out("TEXCOORD9", 9, 1, 4, 4, 3)});
    {
        const auto aligned = AlignVsOutputSignature(vs, ps);
        Check(aligned.has_value(), "align: TEXCOORD9 requiere patch");
        if (aligned) {
            Check(Contains(*aligned,
                           "!30 = !{i32 0, !\"TEXCOORD0\", i8 9, i8 5, !60, i8 2, i32 1, "
                           "i8 4, i32 0, i8 0, !80}"),
                  "align: elemento alineado intacto");
            Check(Contains(*aligned,
                           "!31 = !{i32 1, !\"TEXCOORD9\", i8 9, i8 5, !61, i8 2, i32 1, "
                           "i8 4, i32 6, i8 3, !80}"),
                  "align: TEXCOORD9 r4.w -> r6.w");
            const std::string crlf = ReplaceAll(vs, "\n", "\r\n");
            const std::string expectedCrlf = ReplaceAll(*aligned, "\n", "\r\n");
            const auto alignedCrlf = AlignVsOutputSignature(crlf, ps);
            Check(alignedCrlf.has_value() && *alignedCrlf == expectedCrlf,
                  "align: CRLF preservado byte a byte");
        }
    }
    {
        const std::vector<SigElem> ps2 = {PsIn("TEXCOORD0", 0, 1, 4, 0, 0),
                                          PsIn("TEXCOORD9", 9, 1, 4, 6, 3)};
        const std::string alignedVs = BuildVsLl({Out("TEXCOORD0", 0, 1, 4, 0, 0),
                                                 Out("TEXCOORD9", 9, 1, 4, 6, 3),
                                                 Out("SV_ClipDistance", 0, 1, 1, 7, 0)});
        Check(!AlignVsOutputSignature(alignedVs, ps2).has_value(),
              "align: firma ya alineada -> no-op");
    }
    {
        const std::vector<SigElem> ps2 = {PsIn("TEXCOORD0", 0, 1, 4, 0, 0),
                                          PsIn("TEXCOORD1", 1, 1, 4, 1, 0)};
        const std::string vs2 = BuildVsLl({Out("TEXCOORD0", 0, 1, 4, 0, 0),
                                           Out("TEXCOORD1", 1, 1, 4, 1, 0),
                                           Out("SV_ClipDistance", 0, 1, 1, 1, 2),
                                           Out("SV_CullDistance", 1, 1, 1, 5, 1)});
        const auto aligned = AlignVsOutputSignature(vs2, ps2);
        Check(aligned.has_value(), "align: extra solapado recolocado");
        if (aligned) {
            Check(Contains(*aligned,
                           "!32 = !{i32 2, !\"SV_ClipDistance\", i8 9, i8 5, !62, i8 2, "
                           "i32 1, i8 1, i32 2, i8 0, !80}"),
                  "align: SV_ClipDistance movido a row2 col0");
            Check(Contains(*aligned,
                           "!33 = !{i32 3, !\"SV_CullDistance\", i8 9, i8 5, !63, i8 2, "
                           "i32 1, i8 1, i32 5, i8 1, !80}"),
                  "align: SV_CullDistance libre no se mueve");
        }
    }
    {
        const std::vector<SigElem> psCase = {PsIn("TEXCOORD", 9, 1, 4, 6, 3)};
        const std::string vsCase = BuildVsLl({Out("texcoord", 9, 1, 4, 4, 3)});
        const auto aligned = AlignVsOutputSignature(vsCase, psCase);
        Check(aligned.has_value() && Contains(*aligned, "i32 6, i8 3"),
              "align: match por nombre case-insensitive");
    }
    {
        const std::vector<SigElem> psSem = {PsIn("TEXCOORD", 2, 1, 4, 8, 0)};
        const std::string vsSem = BuildVsLl({Out("TEXCOORD", 1, 1, 4, 2, 0)});
        Check(!AlignVsOutputSignature(vsSem, psSem).has_value(),
              "align: sem_idx distinto no empareja");
    }
    {
        const std::vector<SigElem> psBad = {PsIn("TEXCOORD", 0, 1, 4, 4, 0)};
        const std::string vsBad = BuildVsLl({Out("TEXCOORD", 0, 1, 2, 4, 0)});
        std::string msg;
        const bool threw = ThrowsIr([&]() { (void)AlignVsOutputSignature(vsBad, psBad); }, &msg);
        Check(threw && Contains(msg, "cols"), "align: error por columnas distintas");
    }
}

// ---------------------------------------------------------------------------
// Layout compacto / params VS / guards IR puros
// ---------------------------------------------------------------------------

void TestLayoutAndIrGuards() {
    using namespace mh::dxil;
    using namespace mh::dxil::ir;
    Check(kScratchCap == (48u << 20), "layout: kScratchCap 48 MiB");
    Check(kDrawArgsOffset == 0x03000000u, "layout: kDrawArgsOffset");
    Check(kIndirectCountOffset == 0x0300FFF0u, "layout: kIndirectCountOffset");
    Check(kTrashOffset == 0x03010000u, "layout: kTrashOffset");
    Check(kAsHeaderOffset == 0x03110000u, "layout: kAsHeaderOffset");
    Check(kAsWorklistOffset == 0x03110100u, "layout: kAsWorklistOffset");
    Check(kAsPayloadPoolOffset == 0x03510100u, "layout: kAsPayloadPoolOffset");
    Check(kScratchTotal == 0x04510100u, "layout: kScratchTotal");
    Check(kEmuVsParamsOffset == 0x0300FF00u, "layout: kEmuVsParamsOffset");
    Check(kEmuVsParamsBytes == 32u, "layout: kEmuVsParamsBytes");
    Check(kEmuVsParamsOffset + kEmuVsParamsBytes <= kIndirectCountOffset,
          "layout: params VS no solapa contador");
    Check(std::string(kDxilCodegenRev) == "v11_cg14", "layout: kDxilCodegenRev v11_cg14");

    // FALLBACK: guards vi, sticky posbadvi, saturacion de grupo y clamp.
    {
        const MsConvertResult fb = ConvertMs(kMsPlain, nullptr, false, 0, true, false, 4);
        Check(fb.meta.max_verts == 64 && fb.meta.max_prims == 126, "ir: fb limites");
        Check(Contains(fb.ll, "%emu.posbadvi = alloca i32, align 4"),
              "ir: fb posbadvi alloca");
        Check(Contains(fb.ll, "store i32 -1, i32* %emu.posbadvi, align 4"),
              "ir: fb posbadvi init");
        Check(Contains(fb.ll, "= icmp ult i32 %tid, 64"), "ir: fb guard vi < max_verts");
        Check(Contains(fb.ll, "= and i1 %emu.ok, "), "ir:	fb guard vi_ok con emu.ok");
        Check(Contains(fb.ll, "= select i1 ") && Contains(fb.ll, "i32 50397184"),
              "ir: fb direccion segura TRASH");
        Check(Contains(fb.ll, "%emu.gx2 = select i1 %emu.gx2c"),
              "ir: group index saturation");
        Check(Contains(fb.ll, "%emu.l1c = icmp ult i32 %emu.l1a"),
              "ir: group index step clamp");
        Check(Contains(fb.ll, "%emu.g = select i1 %emu.gc"), "ir: group index final clamp");
        Check(Contains(fb.ll, "%emu.cn3 = select i1 %emu.cn1c"),
              "ir: clamped group count");
        Check(!Contains(fb.ll, "i32 50331648, i32 undef, i32 %emu.dimx"),
              "ir: FALLBACK no publica params VS");
        // Indices acotados a max_verts (<64) y colapso a %emu.gv.
        Check(Contains(fb.ll, "= icmp ult i32 0, 64"), "ir: emit v0 < max_verts");
        Check(Contains(fb.ll, "= icmp ult i32 1, 64"), "ir: emit v1 < max_verts");
        Check(Contains(fb.ll, "= icmp ult i32 2, 64"), "ir: emit v2 < max_verts");
        Check(Contains(fb.ll, "= select i1 ") && CountOf(fb.ll, ", i32 %emu.gv") >= 3,
              "ir: indices colapsan a gv");
    }
    // FAST R16 direct: params record, sin posbadvi, gv16, i16 stores.
    {
        const MsConvertResult r = ConvertMs(kMsPlain, nullptr, true, 0, false, false, 2);
        Check(!Contains(r.ll, "%emu.posbadvi"), "ir: fast no posbadvi");
        Check(Contains(r.ll,
                       "rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 50396928, "
                       "i32 undef, i32 %emu.dimx, i32 %emu.dimy, i32 %emu.dimz, i32 0, "
                       "i8 15, i32 4)"),
              "ir: fast params dims store");
        Check(Contains(r.ll,
                       "rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 50396944, "
                       "i32 undef, i32 %emu.vpxmg, i32 %emu.vpymg, i32 0, i32 0, "
                       "i8 15, i32 4)"),
              "ir: fast params magic store");
        Check(Contains(r.ll, "%emu.vpxok = and i1 %emu.vpxnz, %emu.vpxle"),
              "ir: fast magic safe divisor x");
        Check(Contains(r.ll, "%emu.vpymg = select i1 %emu.vpyok"),
              "ir: fast magic safe divisor y");
        Check(Contains(r.ll, "%emu.vpt0 = icmp eq i32 %emu.tid, 0"),
              "ir: fast params solo tid==0");
        Check(Contains(r.ll, "rawBufferStore.i16"), "ir: fast R16 i16 store");
        Check(Contains(r.ll, "%emu.gv16 = trunc i32 %emu.gv to i16"), "ir: fast gv16");
    }
    // Compacted: clamp atomico del contador a max_prims*3 y params en emu.aw.
    {
        const MsConvertResult r = ConvertMs(kMsPlain, nullptr, true, 0, false, true, 2);
        Check(Contains(r.ll, "%emu.aa1 = add i32 %emu.aa0, 50331648"),
              "ir: compacted draw args base DRAW_ARGS");
        Check(Contains(r.ll, "i32 6, i32 %emu.aa"), "ir: compacted atomic min op 6");
        Check(Contains(r.ll, "icmp ugt i32 ") && Contains(r.ll, ", 378"),
              "ir: compacted overflow > max_prims*3");
        Check(Contains(r.ll, "emu.ek") && Contains(r.ll, "emu.ed"),
              "ir: compacted clamp labels");
        Check(Contains(r.ll, "%emu.cn3 = select i1 %emu.cn1c"),
              "ir: compacted clamped group count");
        Check(CountOf(r.ll, "i32 50396928, i32 undef, i32 %emu.dimx") == 1,
              "ir: compacted params en un unico bloque tid==0");
    }
    // Sticky posbadvi en stores parciales SV_Position repartidos.
    {
        std::string split = ReplaceOnce(kMsPlain,
            "  call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)\n",
            "  call void @dx.op.setMeshOutputCounts(i32 168, i32 4, i32 1)\n"
            "  %inf = bitcast i32 2139095040 to float\n");
        split = ReplaceOnce(split,
            "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 1, float 2.0, i32 %tid)\n",
            "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 1, float 2.0, i32 %tid)\n"
            "  %x = add i32 %tid, 0\n");
        split = ReplaceOnce(split,
            "i8 2, float 3.0, i32 %tid",
            "i8 2, float %inf, i32 %tid");
        const MsConvertResult r = ConvertMs(split, nullptr, false, 0, true, false, 4);
        Check(CountOf(r.ll, "load i32, i32* %emu.posbadvi, align 4") >= 2,
              "ir: posbadvi sticky load por bloque");
        Check(CountOf(r.ll, "select i1 ") >= 2 && Contains(r.ll, "= or i1 "),
              "ir: posbadvi sticky OR");
        // 4 componentes ausentes (2 en cada store parcial) escritos a TRASH.
        Check(CountOf(r.ll, "float 0.000000e+00, float undef, float undef, float undef, i8 1, i32 4") == 4,
              "ir: zero-fill de componentes ausentes en stores parciales");
        Check(CountOf(r.ll, "rawBufferStore.f32") >= 4,
              "ir: rawBufferStore.f32 de zero-fill presentes");
    }
    // Rechazos FALLBACK: fila dinamica y rows > 1.
    {
        const std::string dynRow = ReplaceOnce(
            kMsPlain,
            "i32 171, i32 0, i32 0, i8 0, float 1.0, i32 %tid",
            "i32 171, i32 0, i32 %tid, i8 0, float 1.0, i32 %tid");
        std::string msg;
        Check(ThrowsIr([&]() { (void)ConvertMs(dynRow, nullptr, false, 0, true, false, 4); }, &msg) &&
                  Contains(msg, "row index"),
              "ir: rechaza row dinamico en elemento 1 fila");
        const std::string rows2 = ReplaceOnce(
            kMsPlain,
            "!5 = !{i32 0, !\"SV_Position\", i8 9, i8 3, !7, i8 0, i32 1, i8 4, i32 0, i8 0, null}",
            "!5 = !{i32 0, !\"SV_Position\", i8 9, i8 3, !7, i8 0, i32 2, i8 4, i32 0, i8 0, null}");
        msg.clear();
        Check(ThrowsIr([&]() { (void)ConvertMs(rows2, nullptr, false, 0, true, false, 4); }, &msg) &&
                  Contains(msg, "array signature element"),
              "ir: rechaza rows>1 en FALLBACK");
    }
    // max_groups > 65535: saturacion con intermedios i64 y flag DXIL 0x100000.
    {
        const std::string small = ReplaceOnce(
            ReplaceOnce(kMsPlain, "i32 64, i32 126, i32 2", "i32 3, i32 1, i32 2"),
            "call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)",
            "call void @dx.op.setMeshOutputCounts(i32 168, i32 3, i32 1)");
        const MsConvertResult r = ConvertMs(small, nullptr, false, 0, true, false, 4);
        Check(r.meta.max_groups > 65535, "ir: fallback max_groups > 65535");
        Check(Contains(r.ll, "%emu.gz64 = zext i32 %emu.gz2 to i64"),
              "ir: saturacion grupo i64");
        Check(Contains(r.ll, "mul i64 %emu.gz64, %emu.dy64"),
              "ir: producto grupo i64");
        Check(Contains(r.ll, "%emu.ok = icmp ult i64 %emu.l2b"),
              "ir: ok i64");
        Check(Contains(r.ll, "%emu.cdx64 = zext i32 %emu.cdx to i64"),
              "ir: clamped count i64");
        Check(Contains(r.ll, "%emu.cn3 = trunc i64 %emu.cn2 to i32"),
              "ir: count trunc");
        char flagNeedle[48];
        std::snprintf(flagNeedle, sizeof flagNeedle, "i64 %lld",
                      static_cast<long long>(0x100000LL | 0x10LL));
        Check(Contains(r.ll, flagNeedle), "ir: flag DXIL 0x100000");
    }
    // ConvertMsToVs: marcador od3 del CBV, fmag guardado y sdiv seguro.
    {
        std::string live = ReplaceOnce(
            kMsPlain,
            "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n",
            "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n"
            "  %gid0 = call i32 @dx.op.groupId.i32(i32 94, i32 0)\n"
            "  %gid1 = call i32 @dx.op.groupId.i32(i32 94, i32 1)\n"
            "  %gid2 = call i32 @dx.op.groupId.i32(i32 94, i32 2)\n"
            "  %gf0 = sitofp i32 %gid0 to float\n"
            "  %gf1 = sitofp i32 %gid1 to float\n"
            "  %gf2 = sitofp i32 %gid2 to float\n"
            "  %tf = sitofp i32 %tid to float\n");
        live = ReplaceOnce(live, "i8 0, float 1.0, i32 %tid", "i8 0, float %gf0, i32 %tid");
        live = ReplaceOnce(live, "i8 1, float 2.0, i32 %tid", "i8 1, float %gf1, i32 %tid");
        live = ReplaceOnce(live, "i8 2, float 3.0, i32 %tid", "i8 2, float %gf2, i32 %tid");
        live = ReplaceOnce(live, "i8 3, float 1.0, i32 %tid", "i8 3, float %tf, i32 %tid");
        live = ReplaceOnce(live, "declare i32 @dx.op.threadIdInGroup.i32(i32, i32)\n",
                           "declare i32 @dx.op.groupId.i32(i32, i32)\n"
                           "declare i32 @dx.op.threadIdInGroup.i32(i32, i32)\n");
        const VsConvertResult vs = ConvertMsToVs(live, false);
        Check(Contains(vs.ll, "= extractvalue %dx.types.CBufRet.i32 %emu.o, 3"),
              "vs: lee dword 3 del CBV offset");
        Check(Contains(vs.ll, "%emu.hasm = icmp ne i32 %emu.od3, 0"),
              "vs: hasm usa od3");
        Check(Contains(vs.ll, "br i1 %emu.hasm, label %emu.fmag, label %emu.sdiv"),
              "vs: rama fmag/sdiv");
        Check(Contains(vs.ll, "emu.fmag:"), "vs: bloque fmag presente");
        Check(Contains(vs.ll, "%emu.mxok = icmp ne i32 %emu.mx, 0") &&
                  Contains(vs.ll, "%emu.myok = icmp ne i32 %emu.my, 0") &&
                  Contains(vs.ll, "%emu.magicok = and i1 %emu.mxok, %emu.myok"),
              "vs: valida ambos magics");
        Check(!Contains(vs.ll, "%emu.hasm = icmp ne i32 %emu.px"),
              "vs: hasm no depende de px");
        const std::size_t sdiv = vs.ll.find("emu.sdiv:");
        const std::size_t djoin = vs.ll.find("emu.djoin:");
        Check(sdiv != std::string::npos && djoin != std::string::npos && sdiv < djoin,
              "vs: bloques sdiv/djoin presentes");
        if (sdiv != std::string::npos && djoin != std::string::npos) {
            const std::string slow = vs.ll.substr(sdiv, djoin - sdiv);
            Check(Contains(slow, "urem i32 %emu.g, %emu.dimx") &&
                      Contains(slow, "udiv i32 %emu.g, %emu.dimx") &&
                      Contains(slow, "urem i32 %emu.qs, %emu.dimy") &&
                      Contains(slow, "udiv i32 %emu.qs, %emu.dimy"),
                  "vs: sdiv usa dims en offset 0");
            Check(!Contains(slow, "%emu.px") && !Contains(slow, "%emu.py") &&
                      !Contains(slow, "%emu.mx") && !Contains(slow, "%emu.my") &&
                      !Contains(slow, "rawBufferLoad"),
                  "vs: sdiv no lee offset +16");
        }
        // Partial SV_Position store in VS mode rejected only when sanitizing.
        std::string partial = ReplaceOnce(
            ReplaceOnce(kMsPlain,
                        "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 2, float 3.0, i32 %tid)\n",
                        ""),
            "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 3, float 1.0, i32 %tid)\n",
            "");
        std::string msg;
        Check(ThrowsIr([&]() { (void)ConvertMsToVs(partial, true); }, &msg) &&
                  Contains(msg, "partial SV_Position store in VS mode unsupported"),
              "vs: store parcial SV_Position rechazado con sanitizado");
    }
    // ShouldPreferDirectR16WithMode.
    {
        Check(ShouldPreferDirectR16WithMode(kMsPlain, "auto"),
              "r16mode: auto prefiere direct con setMeshOutputCounts postdominante");
        Check(!ShouldPreferDirectR16WithMode(kMsPlain, "compacted"),
              "r16mode: override compacted");
        Check(ShouldPreferDirectR16WithMode(kMsPlain, "direct"),
              "r16mode: override direct");
        const std::string wave = std::string(kMsPlain) + "\n; @dx.op.waveAllOp\n";
        Check(!ShouldPreferDirectR16WithMode(wave, "auto"),
              "r16mode: wave -> compacted en auto");
        Check(ShouldPreferDirectR16WithMode(wave, "direct"),
              "r16mode: wave + override direct");
        Check(!ShouldPreferDirectR16WithMode(wave, " COMPACTED "),
              "r16mode: trim/lowercase override");
    }
}

// ---------------------------------------------------------------------------
// ps_sanitize (v0.10.10)
// ---------------------------------------------------------------------------

std::string MultiSigFixture(const std::vector<std::pair<long long, std::string>>& elems,
                            const std::string& body, long long flags) {
    std::string refs;
    for (size_t i = 0; i < elems.size(); ++i) {
        if (i) refs += ", ";
        refs += "!" + std::to_string(20 + static_cast<long long>(i));
    }
    std::string out =
        "%struct = type { i32 }\n"
        "define void @main() {\n" +
        body +
        "  ret void\n"
        "}\n"
        "!dx.shaderModel = !{!3}\n"
        "!dx.entryPoints = !{!5}\n"
        "!3 = !{!\"ps\", i32 6, i32 6}\n"
        "!5 = !{void ()* @main, !\"main\", !6, null, !14}\n"
        "!6 = !{!7, !11, null}\n"
        "!7 = !{" + refs + "}\n"
        "!9 = !{i32 0}\n"
        "!10 = !{i32 3, i32 15}\n"
        "!11 = !{!12}\n"
        "!12 = !{i32 0, !\"SV_Target\", i8 9, i8 16, !9, i8 0, i32 1, i8 4, i32 0, i8 0, !10}\n"
        "!14 = !{i32 0, i64 " + std::to_string(flags) + "}\n";
    for (size_t i = 0; i < elems.size(); ++i) {
        out += "!" + std::to_string(20 + static_cast<long long>(i)) + " = !{i32 " +
               std::to_string(elems[i].first) + ", !\"" + elems[i].second +
               "\", i8 9, i8 0, !9, i8 2, i32 1, i8 2, i32 " +
               std::to_string(i) + ", i8 0, !10}\n";
    }
    return out;
}

void TestPsSanitizeV01010() {
    using namespace mh::dxil;
    {
        const std::vector<std::pair<long long, std::string>> elems = {
            {0, "SV_Position"}, {1, "SV_Barycentrics"}, {2, "TEXCOORD"}, {3, "COLOR"}};
        const std::string body =
            "  %a = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 0, i32 undef)\n"
            "  %b = call float @dx.op.loadInput.f32(i32 4, i32 2, i32 0, i8 0, i32 undef)\n"
            "  %c = call float @dx.op.loadInput.f32(i32 4, i32 3, i32 0, i8 1, i32 undef)\n";
        const long long flags = kShaderFlagBarycentrics | 0x10;
        const std::string ll = MultiSigFixture(elems, body, flags);
        const PsBarycentricsLlResult res = SanitizePsBarycentricsLl(ll);
        Check(res.ok && res.status == PsBarycentricsStatus::Sanitized,
              "ps_sanitize: bary en medio sanitizado");
        Check(Contains(res.ll, "!7 = !{!20, !22, !23}"), "ps_sanitize: lista reindexada");
        Check(!Contains(res.ll, "!7 = !{!20, !21"), "ps_sanitize: bary eliminado");
        Check(Contains(res.ll, "!22 = !{i32 1, !\"TEXCOORD\""), "ps_sanitize: TEXCOORD id 2->1");
        Check(Contains(res.ll, "!23 = !{i32 2, !\"COLOR\""), "ps_sanitize: COLOR id 3->2");
        Check(Contains(res.ll, "call float @dx.op.loadInput.f32(i32 4, i32 0,"),
              "ps_sanitize: loadInput id0");
        Check(Contains(res.ll, "call float @dx.op.loadInput.f32(i32 4, i32 1,"),
              "ps_sanitize: loadInput id2->1");
        Check(Contains(res.ll, "call float @dx.op.loadInput.f32(i32 4, i32 2,"),
              "ps_sanitize: loadInput id3->2");
        Check(!Contains(res.ll, "i32 4, i32 3,"), "ps_sanitize: sin id3");
        Check(Contains(res.ll, "!14 = !{i32 0, i64 16}"), "ps_sanitize: flag bary limpiado");
    }
    {
        const std::vector<std::pair<long long, std::string>> elems = {
            {0, "SV_Position"}, {1, "SV_Barycentrics"}, {2, "TEXCOORD"}, {3, "COLOR"}};
        const std::string body =
            "  %a = call float @dx.op.evalCentroid.f32(i32 89, i32 3, i32 0, i8 2)\n"
            "  %b = call float @dx.op.evalSampleIndex.f32(i32 88, i32 2, i32 0, i8 1, i32 0)\n"
            "  %c = call float @dx.op.evalSnapped.f32(i32 87, i32 3, i32 0, i8 0, i32 1, i32 1)\n";
        const std::string ll = MultiSigFixture(elems, body, kShaderFlagBarycentrics);
        const PsBarycentricsLlResult res = SanitizePsBarycentricsLl(ll);
        Check(res.ok && res.status == PsBarycentricsStatus::Sanitized,
              "ps_sanitize: eval* sanitizado");
        Check(Contains(res.ll, "@dx.op.evalCentroid.f32(i32 89, i32 2,"),
              "ps_sanitize: evalCentroid 3->2");
        Check(Contains(res.ll, "@dx.op.evalSampleIndex.f32(i32 88, i32 1,"),
              "ps_sanitize: evalSampleIndex 2->1");
        Check(Contains(res.ll, "@dx.op.evalSnapped.f32(i32 87, i32 2,"),
              "ps_sanitize: evalSnapped 3->2");
        Check(!Contains(res.ll, "i32 89, i32 3,") && !Contains(res.ll, "i32 88, i32 2,") &&
                  !Contains(res.ll, "i32 87, i32 3,"),
              "ps_sanitize: eval ids antiguos reescritos");

        const std::string baryEval = MultiSigFixture(
            elems, "  %a = call float @dx.op.evalCentroid.f32(i32 89, i32 1, i32 0, i8 0)\n",
            kShaderFlagBarycentrics);
        const PsBarycentricsLlResult br = SanitizePsBarycentricsLl(baryEval);
        Check(br.ok && br.status == PsBarycentricsStatus::Used,
              "ps_sanitize: evalCentroid sobre bary -> Used");
        const std::string dynEval = MultiSigFixture(
            elems, "  %a = call float @dx.op.evalCentroid.f32(i32 89, i32 %id, i32 0, i8 0)\n",
            kShaderFlagBarycentrics);
        const PsBarycentricsLlResult dr = SanitizePsBarycentricsLl(dynEval);
        Check(dr.ok && dr.status == PsBarycentricsStatus::Used,
              "ps_sanitize: eval* id dinamico -> Used");
    }
    {
        const std::vector<std::pair<long long, std::string>> elems = {
            {0, "SV_Position"}, {1, "SV_Barycentrics"}, {2, "TEXCOORD"}};
        const std::string unknown = MultiSigFixture(
            elems, "  %a = call float @dx.op.loadInput.f32(i32 4, i32 9, i32 0, i8 0, i32 undef)\n",
            kShaderFlagBarycentrics);
        Check(SanitizePsBarycentricsLl(unknown).status == PsBarycentricsStatus::Used,
              "ps_sanitize: loadInput id desconocido -> Used");
        const std::string nonlit = MultiSigFixture(
            elems, "  %a = call float @dx.op.loadInput.f32(i32 4, i32 %idx, i32 0, i8 0, i32 undef)\n",
            kShaderFlagBarycentrics);
        Check(SanitizePsBarycentricsLl(nonlit).status == PsBarycentricsStatus::Used,
              "ps_sanitize: loadInput id no literal -> Used");
        const std::string malformed = MultiSigFixture(
            elems, "  %a = call float @dx.op.loadInput.f32(i32 4)\n", kShaderFlagBarycentrics);
        Check(SanitizePsBarycentricsLl(malformed).status == PsBarycentricsStatus::Used,
              "ps_sanitize: loadInput malformado -> Used");
        const std::string attrv = MultiSigFixture(
            elems, "  %a = call float @dx.op.attributeAtVertex.f32(i32 86, i32 0, i32 0, i8 0, i32 0)\n",
            kShaderFlagBarycentrics);
        Check(SanitizePsBarycentricsLl(attrv).status == PsBarycentricsStatus::Used,
              "ps_sanitize: attributeAtVertex -> Used");
    }
    {
        const std::vector<std::pair<long long, std::string>> elems = {
            {0, "SV_Position"}, {1, "SV_Barycentrics"}, {2, "TEXCOORD"}};
        std::string ll = MultiSigFixture(elems, "", kShaderFlagBarycentrics);
        ll += "!30 = !{!22}\n";
        const PsBarycentricsLlResult res = SanitizePsBarycentricsLl(ll);
        Check(res.ok && res.status == PsBarycentricsStatus::Sanitized,
              "ps_sanitize: metadata compartida sanitizada");
        Check(Contains(res.ll, "!22 = !{i32 2, !\"TEXCOORD\""),
              "ps_sanitize: nodo compartido no se muta");
        Check(Contains(res.ll, "!30 = !{!22}"), "ps_sanitize: ref compartida intacta");
        Check(Contains(res.ll, "!20 = !{i32 0"), "ps_sanitize: SV_Position intacto");
        Check(Contains(res.ll, "!7 = !{!20, !31}"), "ps_sanitize: lista apunta a copia");
        Check(Contains(res.ll, "!31 = !{i32 1, !\"TEXCOORD\""),
              "ps_sanitize: copia reindexada !31");
    }
}

// ---------------------------------------------------------------------------
// Paridad efectiva de bundles / CRC
// ---------------------------------------------------------------------------

std::wstring TempDirName(const char* tag) {
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    std::string nm = std::string("mh_v01016_") + tag + "_" + std::to_string(ticks);
    std::wstring w(nm.begin(), nm.end());
    std::error_code ec;
    std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    if (ec) base = std::filesystem::path(L".");
    return (base / std::filesystem::path(w)).wstring();
}

void WriteFileText(const std::filesystem::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return;
    if (!s.empty()) out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

void WriteFileBytes(const std::filesystem::path& p, const std::vector<uint8_t>& b) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return;
    if (!b.empty())
        out.write(reinterpret_cast<const char*>(b.data()),
                  static_cast<std::streamsize>(b.size()));
}

void ComputeFallbackLayout(uint32_t maxVerts, uint32_t maxPrims, uint32_t vertexBytes,
                           uint32_t& maxGroups, uint32_t& idxRegion) {
    const uint64_t cap = mh::dxil::kScratchCap;
    const uint64_t ib = static_cast<uint64_t>(maxPrims) * 12ull;
    const uint64_t vb = static_cast<uint64_t>(maxVerts) * vertexBytes;
    const uint64_t denom = ib + vb;
    uint64_t eg = cap / denom;
    uint64_t er = (eg * ib + 255ull) & ~255ull;
    while (eg > 0 && er + eg * vb > cap) --eg;
    maxGroups = static_cast<uint32_t>(eg);
    idxRegion = static_cast<uint32_t>(er);
}

mh::dxil::MetaFile BuildSyntheticMeta(uint64_t layoutHash, bool packed,
                                      const std::vector<uint8_t>& fbCs,
                                      const std::vector<uint8_t>& fbVs,
                                      uint64_t msHash = 0x1111ull) {
    using namespace mh::dxil;
    MetaFile m{};
    m.magic = kMetaMagic;
    m.version = kMetaVersion;
    m.header_size = static_cast<uint16_t>(kMetaHeaderSize);
    m.convert_abi = mh::registry::kConvertAbiCurrent;
    m.reserved0 = 0;
    m.layout_hash = layoutHash;
    m.mesh_group_id = 0x4242;
    m.dxil_ms_hash = msHash;
    m.dxil_ps_hash = 0x2222ull;
    m.dxil_as_hash = 0;
    m.root_sig_hash = 0;
    // fast no disponible (VariantMeta{}).
    m.fast = VariantMeta{};
    const uint32_t maxVerts = 4;
    const uint32_t maxPrims = 8;
    const uint32_t vertexBytes = 16;
    uint32_t maxGroups = 0, idxRegion = 0;
    ComputeFallbackLayout(maxVerts, maxPrims, vertexBytes, maxGroups, idxRegion);
    VariantMeta fb{};
    fb.max_verts = maxVerts;
    fb.max_prims = maxPrims;
    fb.vertex_bytes = vertexBytes;
    fb.max_groups = maxGroups;
    fb.idx_region = idxRegion;
    fb.draw_args_offset = kDrawArgsOffset;
    fb.trash_offset = kTrashOffset;
    fb.numthreads_x = 128;
    fb.numthreads_y = 1;
    fb.numthreads_z = 1;
    fb.index_size = 4;
    fb.flags = kVariantFlagAvailable | kVariantFlagNanSanitized;
    if (packed) fb.flags |= kVariantFlagPackedAttr;
    fb.cs_size = static_cast<uint32_t>(fbCs.size());
    fb.vs_size = static_cast<uint32_t>(fbVs.size());
    fb.cs_crc32 = Crc32Ieee(fbCs.data(), fbCs.size());
    fb.vs_crc32 = Crc32Ieee(fbVs.data(), fbVs.size());
    fb.reserved[0] = fb.reserved[1] = 0;
    m.fallback = fb;
    m.reserved[0] = m.reserved[1] = m.reserved[2] = 0;
    // CRC completo: meta con bundle_crc32 a cero + fbCs + fbVs.
    MetaFile zero = m;
    zero.bundle_crc32 = 0;
    std::vector<uint8_t> combined(sizeof(MetaFile));
    std::memcpy(combined.data(), &zero, sizeof(MetaFile));
    combined.insert(combined.end(), fbCs.begin(), fbCs.end());
    combined.insert(combined.end(), fbVs.begin(), fbVs.end());
    m.bundle_crc32 = Crc32Ieee(combined.data(), combined.size());
    return m;
}

void WriteSyntheticBundle(const std::wstring& dirW, const mh::dxil::MetaFile& meta,
                          const std::vector<uint8_t>& fbCs,
                          const std::vector<uint8_t>& fbVs) {
    const std::filesystem::path dir(dirW);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::vector<uint8_t> metaBytes(sizeof(mh::dxil::MetaFile));
    std::memcpy(metaBytes.data(), &meta, sizeof(mh::dxil::MetaFile));
    WriteFileBytes(dir / L"meta.bin", metaBytes);
    WriteFileBytes(dir / L"fallback_cs.dxil", fbCs);
    WriteFileBytes(dir / L"fallback_vs.dxil", fbVs);
    char crcBuf[16];
    std::snprintf(crcBuf, sizeof crcBuf, "%08x\n", static_cast<unsigned int>(meta.bundle_crc32));
    WriteFileText(dir / L"bundle.crc32", std::string(crcBuf));
}

mh::dxil::FallbackBundleExpectation MakeExpectation(const mh::dxil::MetaFile& meta) {
    mh::dxil::FallbackBundleExpectation exp;
    exp.layout_hash = meta.layout_hash;
    exp.packed_attr = (meta.fallback.flags & mh::dxil::kVariantFlagPackedAttr) != 0u;
    exp.bundle_crc = meta.bundle_crc32;
    exp.max_verts = meta.fallback.max_verts;
    exp.max_prims = meta.fallback.max_prims;
    exp.vertex_bytes = meta.fallback.vertex_bytes;
    exp.max_groups = meta.fallback.max_groups;
    exp.idx_region = meta.fallback.idx_region;
    return exp;
}

void TestBundleParityAndCrc() {
    using namespace mh::dxil;
    const uint64_t layout = 0x0123456789ABCDEFull;
    const std::vector<uint8_t> fbCs = {'F', 'B', 'C', 'S', 1, 2, 3, 4};
    const std::vector<uint8_t> fbVs = {'F', 'B', 'V', 'S', 5, 6, 7, 8};
    const std::wstring root = TempDirName("parity");

    // 1. Nombres de directorio y tabla de compatibilidad.
    {
        const std::wstring revDir = DxilCacheDir(root);
        Check(revDir.size() >= 8 &&
                  revDir.compare(revDir.size() - 8, 8, L"v11_cg14") == 0,
              "bundle: DxilCacheDir usa v11_cg14");
        const std::wstring packedDir = BundleDirWithParity(root, layout, true);
        const std::wstring npDir = BundleDirWithParity(root, layout, false);
        Check(packedDir.size() >= 16 && !BundleDirIsNonPacked(packedDir),
              "bundle: packed dir sin sufijo _np");
        Check(npDir.size() >= 3 && BundleDirIsNonPacked(npDir),
              "bundle: np dir con sufijo _np");
        Check(packedDir == BundleDir(root, layout), "bundle: BundleDir == packed");
        Check(BundleParityCompatible(true, true), "parity: true/true");
        Check(BundleParityCompatible(true, false), "parity: true/false");
        Check(!BundleParityCompatible(false, true), "parity: false/true rechazado");
        Check(BundleParityCompatible(false, false), "parity: false/false");
    }
    auto cleanRoot = [&]() {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(root), ec);
    };

    // 2. No-packed canonico en _np: aceptado por req=false/true y fallback_for_parity.
    {
        cleanRoot();
        const MetaFile meta = BuildSyntheticMeta(layout, false, fbCs, fbVs);
        const std::wstring npDir = BundleDirWithParity(root, layout, false);
        WriteSyntheticBundle(npDir, meta, fbCs, fbVs);
        MetaFile loaded{};
        std::vector<uint8_t> cs, vs;
        std::wstring outDir;
        Check(LoadBundleFromDir(npDir, layout, 0, loaded, nullptr, nullptr, &cs, &vs,
                                nullptr, nullptr, nullptr, &outDir) &&
                  loaded.layout_hash == layout && cs == fbCs && vs == fbVs &&
                  outDir == npDir,
              "bundle: LoadBundleFromDir acepta _np no-packed");
        Check(LoadBundleFromDir(npDir, layout, -1, loaded, nullptr, nullptr, &cs, &vs,
                                nullptr),
              "bundle: LoadBundleFromDir expected=-1 acepta _np no-packed");
        std::vector<uint8_t> cs2, vs2;
        std::wstring dir2;
        Check(LoadBundleWithParity(root, layout, true, loaded, nullptr, nullptr, &cs2, &vs2,
                                   nullptr, nullptr, nullptr, &dir2) &&
                  dir2 == npDir,
              "bundle: WithParity(true) acepta _np no-packed");
        Check(LoadBundleWithParity(root, layout, false, loaded, nullptr, nullptr, &cs2, &vs2,
                                   nullptr, nullptr, nullptr, &dir2) &&
                  dir2 == npDir,
              "bundle: WithParity(false) acepta _np no-packed");
        Check(LoadBundle(root, layout, loaded, nullptr, nullptr, &cs2, &vs2, nullptr, nullptr,
                         nullptr, &dir2) &&
                  dir2 == npDir,
              "bundle: LoadBundle legacy acepta _np no-packed");
        const FallbackBundleExpectation exp = MakeExpectation(meta);
        Check(LoadFallbackBundleValidated(npDir, exp, &cs, &vs, nullptr) && cs == fbCs,
              "bundle: LoadFallbackBundleValidated _np");
        FallbackBundleExpectation bad = exp;
        bad.packed_attr = true;
        Check(!LoadFallbackBundleValidated(npDir, bad, &cs, &vs, nullptr),
              "bundle: expectativa packed rechaza meta no-packed");
        Check(LoadFallbackBundleForParity(root, exp, &cs, &vs, nullptr),
              "bundle: LoadFallbackBundleForParity no-packed");
    }

    // 3. Legacy no-packed en <layout16>: req=true lo acepta, req=false no.
    {
        cleanRoot();
        const MetaFile meta = BuildSyntheticMeta(layout, false, fbCs, fbVs);
        const std::wstring packedDir = BundleDirWithParity(root, layout, true);
        WriteSyntheticBundle(packedDir, meta, fbCs, fbVs);
        MetaFile loaded{};
        std::vector<uint8_t> cs, vs;
        std::wstring dir;
        Check(LoadBundleWithParity(root, layout, true, loaded, nullptr, nullptr, &cs, &vs,
                                   nullptr, nullptr, nullptr, &dir) &&
                  dir == packedDir,
              "bundle: legacy no-packed aceptado con req=true");
        Check(!LoadBundleWithParity(root, layout, false, loaded, nullptr, nullptr, &cs, &vs,
                                    nullptr),
              "bundle: legacy no-packed rechazado con req=false");
        const FallbackBundleExpectation exp = MakeExpectation(meta);
        Check(LoadFallbackBundleForParity(root, exp, &cs, &vs, nullptr),
              "bundle: fallback_for_parity(false) acepta legacy <layout16>");
        Check(LoadBundle(root, layout, loaded, nullptr, nullptr, &cs, &vs, nullptr),
              "bundle: LoadBundle legacy wrapper acepta <layout16> no-packed");
    }

    // 4. Packed en <layout16>: req=true ok, req=false rechazado.
    {
        cleanRoot();
        const MetaFile meta = BuildSyntheticMeta(layout, true, fbCs, fbVs);
        const std::wstring packedDir = BundleDirWithParity(root, layout, true);
        WriteSyntheticBundle(packedDir, meta, fbCs, fbVs);
        MetaFile loaded{};
        std::vector<uint8_t> cs, vs;
        std::wstring dir;
        Check(LoadBundleWithParity(root, layout, true, loaded, nullptr, nullptr, &cs, &vs,
                                   nullptr, nullptr, nullptr, &dir) &&
                  dir == packedDir,
              "bundle: packed aceptado con req=true");
        Check(!LoadBundleWithParity(root, layout, false, loaded, nullptr, nullptr, &cs, &vs,
                                    nullptr),
              "bundle: packed rechazado con req=false");
        Check(!LoadBundleFromDir(packedDir, layout, 0, loaded, nullptr, nullptr, &cs, &vs,
                                 nullptr),
              "bundle: LoadBundleFromDir expected=0 rechaza packed");
        const FallbackBundleExpectation exp = MakeExpectation(meta);
        Check(LoadFallbackBundleValidated(packedDir, exp, &cs, &vs, nullptr),
              "bundle: fallback validado packed");
        Check(LoadFallbackBundleForParity(root, exp, &cs, &vs, nullptr),
              "bundle: fallback_for_parity packed");
    }

    // 5. Packed dentro de _np: rechazo fail-closed.
    {
        cleanRoot();
        const MetaFile meta = BuildSyntheticMeta(layout, true, fbCs, fbVs);
        const std::wstring npDir = BundleDirWithParity(root, layout, false);
        WriteSyntheticBundle(npDir, meta, fbCs, fbVs);
        MetaFile loaded{};
        std::vector<uint8_t> cs, vs;
        Check(!LoadBundleFromDir(npDir, layout, -1, loaded, nullptr, nullptr, &cs, &vs,
                                 nullptr),
              "bundle: meta packed en _np rechazado (expected=-1)");
        Check(!LoadBundleWithParity(root, layout, false, loaded, nullptr, nullptr, &cs, &vs,
                                    nullptr),
              "bundle: meta packed en _np rechazado req=false");
        Check(!LoadBundleWithParity(root, layout, true, loaded, nullptr, nullptr, &cs, &vs,
                                    nullptr),
              "bundle: meta packed en _np rechazado req=true");
        const FallbackBundleExpectation exp = MakeExpectation(meta);
        Check(!LoadFallbackBundleValidated(npDir, exp, &cs, &vs, nullptr),
              "bundle: fallback rechaza packed en _np");
    }

    // 6. Flag desconocido.
    {
        cleanRoot();
        MetaFile meta = BuildSyntheticMeta(layout, true, fbCs, fbVs);
        meta.fallback.flags |= (1u << 11);  // fuera de kKnownVariantFlagsMask (0x3FF)
        const std::wstring packedDir = BundleDirWithParity(root, layout, true);
        WriteSyntheticBundle(packedDir, meta, fbCs, fbVs);
        MetaFile loaded{};
        std::vector<uint8_t> cs, vs;
        Check(!LoadBundleFromDir(packedDir, layout, 1, loaded, nullptr, nullptr, &cs, &vs,
                                 nullptr),
              "bundle: flag desconocido rechazado por LoadBundleFromDir");
        Check(!LoadBundleWithParity(root, layout, true, loaded, nullptr, nullptr, &cs, &vs,
                                    nullptr),
              "bundle: flag desconocido rechazado por WithParity");
        const FallbackBundleExpectation exp = MakeExpectation(meta);
        Check(!LoadFallbackBundleValidated(packedDir, exp, &cs, &vs, nullptr),
              "bundle: flag desconocido rechazado por fallback validado");
        Check(!BundleFlagsValidForTest(meta),
              "bundle: BundleFlagsValidForTest rechaza flag desconocido");
    }

    // 7. CRC manipulado (artefacto y meta.bundle_crc32).
    {
        cleanRoot();
        const MetaFile meta = BuildSyntheticMeta(layout, true, fbCs, fbVs);
        const std::wstring packedDir = BundleDirWithParity(root, layout, true);
        WriteSyntheticBundle(packedDir, meta, fbCs, fbVs);
        {
            std::vector<uint8_t> tampered = fbCs;
            tampered[0] ^= 0x40u;
            WriteFileBytes(std::filesystem::path(packedDir) / L"fallback_cs.dxil", tampered);
        }
        MetaFile loaded{};
        std::vector<uint8_t> cs, vs;
        Check(!LoadBundleFromDir(packedDir, layout, 1, loaded, nullptr, nullptr, &cs, &vs,
                                 nullptr),
              "bundle: artefacto manipulado rechazado por LoadBundleFromDir");
        Check(!LoadBundleWithParity(root, layout, true, loaded, nullptr, nullptr, &cs, &vs,
                                    nullptr),
              "bundle: artefacto manipulado rechazado por WithParity");
        const FallbackBundleExpectation exp = MakeExpectation(meta);
        Check(!LoadFallbackBundleValidated(packedDir, exp, &cs, &vs, nullptr),
              "bundle: artefacto manipulado rechazado por fallback validado");
    }
    {
        cleanRoot();
        MetaFile meta = BuildSyntheticMeta(layout, true, fbCs, fbVs);
        meta.bundle_crc32 ^= 1u;  // CRC esperado manipulado; artefactos intactos
        const std::wstring packedDir = BundleDirWithParity(root, layout, true);
        WriteSyntheticBundle(packedDir, meta, fbCs, fbVs);
        MetaFile loaded{};
        std::vector<uint8_t> cs, vs;
        Check(!LoadBundleFromDir(packedDir, layout, 1, loaded, nullptr, nullptr, &cs, &vs,
                                 nullptr),
              "bundle: CRC completo manipulado rechazado por LoadBundleFromDir");
        FallbackBundleExpectation exp = MakeExpectation(meta);
        exp.bundle_crc = meta.bundle_crc32;  // expectativa coincide con meta manipulado
        Check(!LoadFallbackBundleValidated(packedDir, exp, &cs, &vs, nullptr),
              "bundle: CRC completo manipulado rechazado por fallback validado");
    }
    // 8. Expectativa fallback mismatch (campos de layout / crc 0).
    {
        cleanRoot();
        const MetaFile meta = BuildSyntheticMeta(layout, true, fbCs, fbVs);
        const std::wstring packedDir = BundleDirWithParity(root, layout, true);
        WriteSyntheticBundle(packedDir, meta, fbCs, fbVs);
        std::vector<uint8_t> cs, vs;
        FallbackBundleExpectation exp = MakeExpectation(meta);
        exp.max_verts += 1;
        Check(!LoadFallbackBundleValidated(packedDir, exp, &cs, &vs, nullptr),
              "bundle: expectativa max_verts distinta rechazada");
        exp = MakeExpectation(meta);
        exp.bundle_crc = 0;
        Check(!LoadFallbackBundleValidated(packedDir, exp, &cs, &vs, nullptr),
              "bundle: expectativa bundle_crc=0 rechazada");
        exp = MakeExpectation(meta);
        exp.layout_hash ^= 1ull;
        Check(!LoadFallbackBundleValidated(packedDir, exp, &cs, &vs, nullptr),
              "bundle: expectativa layout_hash distinto rechazada");
    }
    cleanRoot();
}

// ---------------------------------------------------------------------------
// DXC real: paridad efectiva al convertir/escribir/cachear
// ---------------------------------------------------------------------------

#if defined(MESH_HYBRID_TEST_WITH_DXIL) && defined(MESH_HYBRID_WITH_DXC)
bool LooksLikeDxcUnavailable(const std::string& err) {
    return Contains(err, "dxcompiler.dll unavailable") ||
           Contains(err, "no dxcompiler.dll") ||
           Contains(err, "failed to load dxcompiler.dll") ||
           Contains(err, "DxcCreateInstance") ||
           Contains(err, "without MESH_HYBRID_WITH_DXC") ||
           Contains(err, "exception loading dxcompiler.dll");
}
#endif

void TestBundleParityDxc() {
#if defined(MESH_HYBRID_TEST_WITH_DXIL) && defined(MESH_HYBRID_WITH_DXC)
    using namespace mh::dxil;
    static const char* kMsNoCompress = R"HLSL(
struct VSOut { float4 pos : SV_Position; };
[numthreads(32, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[8], out indices uint3 tris[12])
{
    SetMeshOutputCounts(8, 12);
    if (gtid < 8) {
        VSOut v;
        v.pos = float4(gtid * 0.1, 0.0, 0.5, 1.0);
        verts[gtid] = v;
    }
    if (gtid < 12) {
        tris[gtid] = uint3(0, 1, 2);
    }
}
)HLSL";
    static const char* kMsCompress = R"HLSL(
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(32, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[8], out indices uint3 tris[12])
{
    SetMeshOutputCounts(8, 12);
    if (gtid < 8) {
        VSOut v;
        v.pos = float4(gtid * 0.1, 0.0, 0.5, 1.0);
        v.nrm = float3(0.0, 0.0, 1.0);
        verts[gtid] = v;
    }
    if (gtid < 12) {
        tris[gtid] = uint3(0, 1, 2);
    }
}
)HLSL";
    static const char* kPsPos = R"HLSL(
struct PSIn { float4 pos : SV_Position; };
float4 main(PSIn i) : SV_Target { return float4(i.pos.xy, 0.0, 1.0); }
)HLSL";
    static const char* kPsNrm = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; };
float4 main(PSIn i) : SV_Target { return float4(i.nrm, 1.0); }
)HLSL";

    auto runCase = [](const char* msHlsl, const char* psHlsl, bool packedRequest,
                      const char* tag, uint32_t expectedPackedFlag,
                      bool expectCacheHit) -> bool {
        std::vector<uint8_t> msBlob, psBlob;
        std::string err;
        if (dxc::CompileHlsl(msHlsl, L"ms_6_6", &msBlob, &err) != 0) {
            if (LooksLikeDxcUnavailable(err)) {
                std::printf("test_v01016_dxil: SKIP bundle dxc (%s)\n", err.c_str());
                return true;
            }
            Check(false, ("DXC compile MS bundle parity failed: " + err).c_str());
            return false;
        }
        if (dxc::CompileHlsl(psHlsl, L"ps_6_6", &psBlob, &err) != 0) {
            Check(false, ("DXC compile PS bundle parity failed: " + err).c_str());
            return false;
        }
        std::string msLl, derr;
        if (dxc::Disassemble(msBlob, &msLl, &derr) != 0) {
            Check(false, ("DXC disassemble MS bundle parity failed: " + derr).c_str());
            return false;
        }
        ir::MsInfo info;
        try {
            info = ir::ParseMsInfo(msLl);
        } catch (const std::exception& e) {
            Check(false, (std::string("ParseMsInfo failed: ") + e.what()).c_str());
            return false;
        }
        const uint64_t ms8 = Sha256Hash64(msBlob.data(), msBlob.size());
        const uint64_t ps8 = Sha256Hash64(psBlob.data(), psBlob.size());
        const bool lower16 = info.has_native16_types || ((info.shader_flags & 0x20LL) != 0);
        const uint64_t layout = ComputeLayoutHash(
            mh::registry::kConvertAbiCurrent, ms8, ps8, 0, 0,
            static_cast<uint16_t>(info.ntx), static_cast<uint16_t>(info.nty),
            static_cast<uint16_t>(info.ntz),
            static_cast<uint16_t>(info.max_verts), static_cast<uint16_t>(info.max_prims),
            3u, lower16);
        const std::wstring root = TempDirName(tag);
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(root), ec);
        auto run = [&](bool packed) {
            ConvertRequest req;
            req.ms_bytecode = msBlob;
            req.ps_bytecode = psBlob;
            req.layout_hash = layout;
            req.dxil_ms_hash = ms8;
            req.dxil_ps_hash = ps8;
            req.root_sig_hash = 0;
            req.shader_max_verts = static_cast<uint32_t>(info.max_verts);
            req.shader_max_prims = static_cast<uint32_t>(info.max_prims);
            req.index_size = 4;
            req.uvi_size = 4;
            req.output_topology = 3;
            req.needs_lower16 = lower16;
            req.allow_fast = false;
            req.force_fallback = true;
            req.packed_attr = packed;
            req.cache_root = root;
            return ConvertMeshShader(req);
        };
        ConvertResult r = run(packedRequest);
        Check(r.ok, ("bundle dxc convert ok: " + std::string(tag) + " " + r.reason).c_str());
        if (!r.ok) return false;
        const bool effPacked = (r.meta.fallback.flags & kVariantFlagPackedAttr) != 0u;
        Check(effPacked == (expectedPackedFlag != 0u),
              ("bundle dxc effective PACKED flag: " + std::string(tag)).c_str());
        const std::wstring expectedDir =
            BundleDirWithParity(root, layout, expectedPackedFlag != 0u);
        Check(r.bundle_dir == expectedDir,
              ("bundle dxc canonical dir: " + std::string(tag)).c_str());
        Check(std::filesystem::exists(std::filesystem::path(expectedDir) / L"meta.bin"),
              ("bundle dxc canonical meta.bin: " + std::string(tag)).c_str());
        const std::wstring otherDir =
            BundleDirWithParity(root, layout, expectedPackedFlag == 0u);
        Check(!std::filesystem::exists(std::filesystem::path(otherDir) / L"meta.bin"),
              ("bundle dxc no escribe dir de paridad opuesta: " + std::string(tag)).c_str());
        if (expectCacheHit) {
            ConvertResult r2 = run(packedRequest);
            Check(r2.ok && r2.from_cache && r2.bundle_dir == expectedDir,
                  ("bundle dxc cache hit por paridad: " + std::string(tag)).c_str());
        }
        std::filesystem::remove_all(std::filesystem::path(root), ec);
        return true;
    };

    // Validacion DXC real de las variantes IR nuevas (direct/compacted/R32/fallback/VS).
    {
        struct DxcVariantCase { const char* ms; const char* ps; const char* tag; };
        const DxcVariantCase cases[2] = {
            {kMsNoCompress, kPsPos, "nocompress"},
            {kMsCompress, kPsNrm, "compress"}};
        for (const DxcVariantCase& vc : cases) {
            std::vector<uint8_t> msBlob, psBlob;
            std::string err;
            if (dxc::CompileHlsl(vc.ms, L"ms_6_6", &msBlob, &err) != 0) {
                if (LooksLikeDxcUnavailable(err)) {
                    std::printf("test_v01016_dxil: SKIP dxc variants (%s)\n", err.c_str());
                    break;
                }
                Check(false, ("DXC compile MS variants failed: " + err).c_str());
                continue;
            }
            if (dxc::CompileHlsl(vc.ps, L"ps_6_6", &psBlob, &err) != 0) {
                Check(false, ("DXC compile PS variants failed: " + err).c_str());
                continue;
            }
            std::string msLl, psLl, derr;
            if (dxc::Disassemble(msBlob, &msLl, &derr) != 0 ||
                dxc::Disassemble(psBlob, &psLl, &derr) != 0) {
                Check(false, ("DXC disassemble variants failed: " + derr).c_str());
                continue;
            }
            std::vector<ir::SigElem> psInputs;
            try {
                psInputs = ir::ParsePsInputs(psLl);
            } catch (const std::exception& e) {
                Check(false, (std::string("ParsePsInputs variants failed: ") + e.what()).c_str());
                continue;
            }
            auto checkAssembles = [&](const std::string& label, const std::string& ll) {
                std::vector<uint8_t> blob;
                std::string aerr;
                const int32_t hr = dxc::Assemble(ll, &blob, &aerr);
                Check(hr == 0 && !blob.empty(),
                      (std::string("dxc variant assemble ") + vc.tag + " " + label + ": " +
                       aerr).c_str());
            };
            try {
                const ir::MsConvertResult fb =
                    ir::ConvertMs(msLl, &psInputs, false, 0, true, false, 4);
                checkAssembles("fallback", fb.ll);
                const ir::MsConvertResult r16d =
                    ir::ConvertMs(msLl, &psInputs, true, 0, true, false, 2);
                checkAssembles("r16_direct", r16d.ll);
                const ir::MsConvertResult r16c =
                    ir::ConvertMs(msLl, &psInputs, true, 0, true, true, 2);
                checkAssembles("r16_compacted", r16c.ll);
                const ir::MsConvertResult r32 =
                    ir::ConvertMs(msLl, &psInputs, true, 0, true, false, 4);
                checkAssembles("r32_legacy", r32.ll);
                const ir::VsConvertResult vs = ir::ConvertMsToVs(msLl, true);
                checkAssembles("fast_vs_san", vs.ll);
                const ir::VsConvertResult vsNoSan = ir::ConvertMsToVs(msLl, false);
                checkAssembles("fast_vs_nosan", vsNoSan.ll);
            } catch (const std::exception& e) {
                Check(false, (std::string("dxc convert variants ") + vc.tag + ": " + e.what()).c_str());
            }
        }
    }

    // Gate FAST real: MS plano -> FAST disponible; MS con wave -> FALLBACK.
    {
        static const char* kWaveMs = R"HLSL(
struct VSOut { float4 pos : SV_Position; };
[numthreads(32, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[8], out indices uint3 tris[12])
{
    SetMeshOutputCounts(8, 12);
    uint w = WaveReadLaneFirst(gtid);
    if (gtid < 8) {
        VSOut v;
        v.pos = float4((float)w * 0.05, 0.0, 0.5, 1.0);
        verts[gtid] = v;
    }
    if (gtid < 12) {
        tris[gtid] = uint3(0, 1, 2);
    }
}
)HLSL";
        auto runFastGate = [&](const char* msHlsl, bool expectFast, const char* tag) {
            std::vector<uint8_t> msB, psB;
            std::string err;
            if (dxc::CompileHlsl(msHlsl, L"ms_6_6", &msB, &err) != 0) {
                if (LooksLikeDxcUnavailable(err)) {
                    std::printf("test_v01016_dxil: SKIP fast gate dxc (%s)\n", err.c_str());
                    return;
                }
                Check(false, ("DXC compile fast gate MS failed: " + err).c_str());
                return;
            }
            if (dxc::CompileHlsl(kPsPos, L"ps_6_6", &psB, &err) != 0) {
                Check(false, ("DXC compile fast gate PS failed: " + err).c_str());
                return;
            }
            std::string msLl, derr;
            if (dxc::Disassemble(msB, &msLl, &derr) != 0) {
                Check(false, ("DXC disassemble fast gate MS failed: " + derr).c_str());
                return;
            }
            ir::MsInfo info;
            try {
                info = ir::ParseMsInfo(msLl);
            } catch (const std::exception& e) {
                Check(false, (std::string("fast gate ParseMsInfo failed: ") + e.what()).c_str());
                return;
            }
            const uint64_t ms8 = Sha256Hash64(msB.data(), msB.size());
            const uint64_t ps8 = Sha256Hash64(psB.data(), psB.size());
            const bool lower16 = info.has_native16_types || ((info.shader_flags & 0x20LL) != 0);
            const uint64_t layout = ComputeLayoutHash(
                mh::registry::kConvertAbiCurrent, ms8, ps8, 0, 0,
                static_cast<uint16_t>(info.ntx), static_cast<uint16_t>(info.nty),
                static_cast<uint16_t>(info.ntz),
                static_cast<uint16_t>(info.max_verts),
                static_cast<uint16_t>(info.max_prims), 3u, lower16);
            const std::wstring root = TempDirName(tag);
            std::error_code ec;
            std::filesystem::remove_all(std::filesystem::path(root), ec);
            ConvertRequest req;
            req.ms_bytecode = msB;
            req.ps_bytecode = psB;
            req.layout_hash = layout;
            req.dxil_ms_hash = ms8;
            req.dxil_ps_hash = ps8;
            req.root_sig_hash = 0;
            req.shader_max_verts = static_cast<uint32_t>(info.max_verts);
            req.shader_max_prims = static_cast<uint32_t>(info.max_prims);
            req.index_size = 4;
            req.uvi_size = 4;
            req.output_topology = 3;
            req.needs_lower16 = lower16;
            req.allow_fast = true;
            req.force_fallback = false;
            req.trust_asset_finite = false;
            req.packed_attr = false;
            req.cache_root = root;
            const ConvertResult r = ConvertMeshShader(req);
            Check(r.ok, ("fast gate convert ok: " + std::string(tag) + " " + r.reason).c_str());
            const bool fastAvail = (r.meta.fast.flags & kVariantFlagAvailable) != 0u;
            const bool fbAvail = (r.meta.fallback.flags & kVariantFlagAvailable) != 0u;
            Check(fbAvail, ("fast gate fallback disponible: " + std::string(tag)).c_str());
            if (expectFast) {
                Check(fastAvail && !r.fast_cs.empty() && !r.fast_vs.empty(),
                      ("fast gate permite MS plano: " + std::string(tag)).c_str());
                Check((r.meta.fast.flags & kVariantFlagIndexOnly) != 0u &&
                          (r.meta.fast.flags & kVariantFlagNanSanitized) != 0u,
                      ("fast gate flags FAST: " + std::string(tag)).c_str());
            } else {
                Check(!fastAvail && r.fast_cs.empty() && r.fast_vs.empty(),
                      ("fast gate bloquea wave -> FALLBACK: " + std::string(tag)).c_str());
                Check(r.tier0_vs.empty(),
                      ("fast gate Tier-0 solo si FAST: " + std::string(tag)).c_str());
            }
            std::filesystem::remove_all(std::filesystem::path(root), ec);
        };
        runFastGate(kMsNoCompress, true, "fastgate_plain");
        runFastGate(kWaveMs, false, "fastgate_wave");
    }

    // MS sin atributos comprimibles con packed_attr=true -> canonico _np y
    // reutilizable en la segunda llamada (tambien con packed_attr=true).
    runCase(kMsNoCompress, kPsPos, true, "nocompress", 0, true);

    // MS comprimible: packed_attr=true -> <layout16> packed; la misma cache con
    // packed_attr=false debe ignorar el packed legacy y escribir _np.
    {
        const std::wstring root = TempDirName("compress");
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(root), ec);
        auto compilePair = [&](std::vector<uint8_t>& msB, std::vector<uint8_t>& psB,
                               ir::MsInfo& info) -> bool {
            std::string err;
            if (dxc::CompileHlsl(kMsCompress, L"ms_6_6", &msB, &err) != 0) {
                if (LooksLikeDxcUnavailable(err)) {
                    std::printf("test_v01016_dxil: SKIP bundle dxc (%s)\n", err.c_str());
                    return false;
                }
                Check(false, ("DXC compile MS compress failed: " + err).c_str());
                return false;
            }
            if (dxc::CompileHlsl(kPsNrm, L"ps_6_6", &psB, &err) != 0) {
                Check(false, ("DXC compile PS compress failed: " + err).c_str());
                return false;
            }
            std::string msLl, derr;
            if (dxc::Disassemble(msB, &msLl, &derr) != 0) {
                Check(false, ("DXC disassemble MS compress failed: " + derr).c_str());
                return false;
            }
            try {
                info = ir::ParseMsInfo(msLl);
            } catch (const std::exception& e) {
                Check(false, (std::string("ParseMsInfo compress failed: ") + e.what()).c_str());
                return false;
            }
            return true;
        };
        std::vector<uint8_t> msB, psB;
        ir::MsInfo info;
        if (compilePair(msB, psB, info)) {
            const uint64_t ms8 = Sha256Hash64(msB.data(), msB.size());
            const uint64_t ps8 = Sha256Hash64(psB.data(), psB.size());
            const bool lower16 = info.has_native16_types || ((info.shader_flags & 0x20LL) != 0);
            const uint64_t layout = ComputeLayoutHash(
                mh::registry::kConvertAbiCurrent, ms8, ps8, 0, 0,
                static_cast<uint16_t>(info.ntx), static_cast<uint16_t>(info.nty),
                static_cast<uint16_t>(info.ntz),
                static_cast<uint16_t>(info.max_verts),
                static_cast<uint16_t>(info.max_prims), 3u, lower16);
            auto run = [&](bool packed) {
                ConvertRequest req;
                req.ms_bytecode = msB;
                req.ps_bytecode = psB;
                req.layout_hash = layout;
                req.dxil_ms_hash = ms8;
                req.dxil_ps_hash = ps8;
                req.root_sig_hash = 0;
                req.shader_max_verts = static_cast<uint32_t>(info.max_verts);
                req.shader_max_prims = static_cast<uint32_t>(info.max_prims);
                req.index_size = 4;
                req.uvi_size = 4;
                req.output_topology = 3;
                req.needs_lower16 = lower16;
                req.allow_fast = false;
                req.force_fallback = true;
                req.packed_attr = packed;
                req.cache_root = root;
                return ConvertMeshShader(req);
            };
            ConvertResult rPacked = run(true);
            Check(rPacked.ok, ("bundle dxc compress packed ok: " + rPacked.reason).c_str());
            if (rPacked.ok) {
                const bool eff =
                    (rPacked.meta.fallback.flags & kVariantFlagPackedAttr) != 0u;
                Check(eff, "bundle dxc compress effective packed=true");
                Check(rPacked.bundle_dir ==
                          BundleDirWithParity(root, layout, true),
                      "bundle dxc compress escribe <layout16>");
            }
            ConvertResult rNp = run(false);
            Check(rNp.ok && !rNp.from_cache,
                  ("bundle dxc compress packed=false no reutiliza packed: " + rNp.reason).c_str());
            if (rNp.ok) {
                Check(rNp.bundle_dir == BundleDirWithParity(root, layout, false),
                      "bundle dxc compress packed=false escribe _np");
            }
            ConvertResult rAgain = run(false);
            Check(rAgain.ok && rAgain.from_cache,
                  "bundle dxc compress _np cache hit");
            ConvertResult rPackedAgain = run(true);
            Check(rPackedAgain.ok && rPackedAgain.from_cache &&
                      rPackedAgain.bundle_dir == BundleDirWithParity(root, layout, true),
                  "bundle dxc compress packed=true prefiere packed cache");
        }
        std::filesystem::remove_all(std::filesystem::path(root), ec);
    }
#else
    std::printf("test_v01016_dxil: SKIP bundle dxc (sin MESH_HYBRID_WITH_DXC)\n");
#endif
}

}  // namespace

int test_v01016_dxil_main() {
    g_failures = 0;
    TestVsModeBlockerAndCounts();
    TestPerPrimitiveFailClosed();
    TestSystemGeneratedPsInputCaseInsensitive();
    TestAlignVsOutputSignature();
    TestLayoutAndIrGuards();
    TestPsSanitizeV01010();
    TestBundleParityAndCrc();
    TestBundleParityDxc();
    if (g_failures == 0) {
        std::printf("test_v01016_dxil: OK\n");
    }
    return g_failures;
}
