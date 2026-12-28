// Pruebas unitarias Hito 9 (v0.10.0, paridad con Rust affa8fe):
//  - static_topo (Bloque 1): elegibilidad de topologia estatica sobre IR
//    sintetico, rechazos (UAV/payload/topologia/no-MS/getMeshPayload) y
//    fixtures reales opcionales.
//  - ConvertMsToVs (Bloque 0): division magica 32-bit (fdiv/sdiv/djoin),
//    redireccion de phis hacia emu.djoin y DCE por liveness.
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "../../src/dxil/dxil_converter.h"
#include "../../src/dxil/llvm_ir.h"
#include "../../src/dxil/ps_sanitize.h"
#include "../../src/dxil/static_topo.h"

#ifdef MESH_HYBRID_TEST_WITH_DXIL
#include "../../src/dxil/dxc_com.h"
#endif

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito9_dxil: %s\n", what);
        ++g_failures;
    }
}

std::string ReplaceOnce(std::string s, const std::string& from, const std::string& to) {
    const size_t pos = s.find(from);
    if (pos != std::string::npos) s.replace(pos, from.size(), to);
    return s;
}

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

bool FileExists(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return in.good();
}

std::vector<uint8_t> ReadFileBytes(const std::string& path) {
    std::vector<uint8_t> bytes;
    std::ifstream in(path, std::ios::binary);
    if (!in) return bytes;
    in.seekg(0, std::ios::end);
    const std::streamoff n = in.tellg();
    in.seekg(0, std::ios::beg);
    if (n > 0) {
        bytes.resize(static_cast<size_t>(n));
        in.read(reinterpret_cast<char*>(bytes.data()), n);
    }
    return bytes;
}

std::string FindExisting(const std::vector<std::string>& candidates) {
    for (const std::string& c : candidates) {
        if (FileExists(c)) return c;
    }
    return std::string();
}

// Fixture de static_topo.rs (SYNTH_STATIC_MS).
const char* kSynthStaticMs = R"IR(target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"
%dx.types.Handle = type { i8* }
%dx.types.ResBind = type { i32, i32, i32, i8 }
%dx.types.ResourceProperties = type { i32, i32 }
%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }
%dx.types.CBufRet.f32 = type { float, float, float, float }
define void @main() {
  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)
  %h_srv_r = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 2, i32 2, i32 0, i8 0 }, i32 2, i1 false)
  %h_srv = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %h_srv_r, %dx.types.ResourceProperties { i32 11, i32 0 })
  %h_cam_r = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 0, i8 2 }, i32 0, i1 false)
  %h_cam = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %h_cam_r, %dx.types.ResourceProperties { i32 13, i32 64 })
  call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 96)
  %cam = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %h_cam, i32 0)
  %cx = extractvalue %dx.types.CBufRet.f32 %cam, 0
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 0, float %cx, i32 %tid)
  %ld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle %h_srv, i32 %tid, i32 undef, i8 7, i32 4)
  %i0 = extractvalue %dx.types.ResRet.i32 %ld, 0
  %i1 = extractvalue %dx.types.ResRet.i32 %ld, 1
  %i2 = extractvalue %dx.types.ResRet.i32 %ld, 2
  call void @dx.op.emitIndices(i32 169, i32 %tid, i32 %i0, i32 %i1, i32 %i2)
  ret void
}
declare i32 @dx.op.threadIdInGroup.i32(i32, i32)
declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)
declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)
declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32)
declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32)
declare void @dx.op.setMeshOutputCounts(i32, i32, i32)
declare void @dx.op.storeVertexOutput.f32(i32, i32, i32, i8, float, i32)
declare void @dx.op.emitIndices(i32, i32, i32, i32, i32)
!dx.shaderModel = !{!0}
!dx.entryPoints = !{!1}
!0 = !{!"ms", i32 6, i32 6}
!1 = !{void ()* @main, !"main", !2, null, !4}
!2 = !{null, !3, null}
!3 = !{!5}
!4 = !{i32 0, i64 0, i32 9, !6}
!5 = !{i32 0, !"SV_Position", i8 9, i8 3, !7, i8 0, i32 1, i8 4, i32 0, i8 0, null}
!6 = !{!8, i32 64, i32 126, i32 2, i32 0}
!7 = !{i32 0}
!8 = !{i32 128, i32 1, i32 1}
)IR";

// MS minimo tipo kMsTriLl con groupId/tid vivos, una instruccion muerta usada
// solo por emitIndices, y un phi original que referencia el bloque de entrada.
const char* kMsMagicLith = R"IR(target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"
%dx.types.Handle = type { i8* }
define void @main() {
  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)
  %gid = call i32 @dx.op.groupId.i32(i32 94, i32 0)
  %gidy = call i32 @dx.op.groupId.i32(i32 94, i32 1)
  %gidz = call i32 @dx.op.groupId.i32(i32 94, i32 2)
  %dead = urem i32 %tid, 7
  %tidf = sitofp i32 %tid to float
  %gidf = sitofp i32 %gid to float
  %gidfy = sitofp i32 %gidy to float
  %gidfz = sitofp i32 %gidz to float
  call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)
  call void @dx.op.emitIndices(i32 169, i32 %tid, i32 %dead, i32 1, i32 2)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 0, float %tidf, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 1, float %gidf, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 2, float %gidfy, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 3, float 1.000000e+00, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 0, float %gidfz, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 1, float 0.500000e+00, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 2, float 0.250000e+00, i32 %tid)
  %c = icmp sgt i32 %tid, 0
  br i1 %c, label %10, label %12
; <label>:10
  br label %12
; <label>:12
  %p = phi i32 [ 1, %0 ], [ 2, %10 ]
  %pf = sitofp i32 %p to float
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 1, float %pf, i32 %tid)
  ret void
}
declare i32 @dx.op.threadIdInGroup.i32(i32, i32) #0
declare i32 @dx.op.groupId.i32(i32, i32) #0
declare void @dx.op.setMeshOutputCounts(i32, i32, i32) #1
declare void @dx.op.emitIndices(i32, i32, i32, i32, i32) #1
declare void @dx.op.storeVertexOutput.f32(i32, i32, i32, i8, float, i32) #1
attributes #0 = { nounwind readnone }
attributes #1 = { nounwind }
!dx.shaderModel = !{!0}
!dx.version = !{!10}
!dx.valver = !{!11}
!dx.entryPoints = !{!1}
!0 = !{!"ms", i32 6, i32 5}
!10 = !{i32 1, i32 5}
!11 = !{i32 1, i32 9}
!1 = !{void ()* @main, !"main", !2, null, !7}
!2 = !{null, !3, null}
!3 = !{!4, !5}
!4 = !{i32 0, !"SV_Position", i8 9, i8 3, !6, i8 4, i32 1, i8 4, i32 0, i8 0, null}
!5 = !{i32 1, !"NORMAL", i8 9, i8 0, !6, i8 2, i32 1, i8 3, i32 1, i8 0, null}
!6 = !{i32 0}
!7 = !{i32 0, i64 0, i32 9, !8}
!8 = !{!9, i32 64, i32 126, i32 2, i32 0}
!9 = !{i32 32, i32 1, i32 1}
)IR";

void TestStaticTopo() {
    using mh::dxil::AnalyzeStaticTopologyEligibility;
    using mh::dxil::AnalyzeStaticTopologyEligibilityFromDxbc;
    using mh::dxil::StaticTopologyInfo;

    // 1. Fixture sintetico: excluye CBV camara, captura SRV y prim count const.
    {
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(kSynthStaticMs);
        Check(info.eligible, "static_topo synth eligible");
        Check(!info.blocker.has_value(), "static_topo synth no blocker");
        Check(info.srv_bindings.size() == 1 && info.srv_bindings[0].first == 0u &&
                  info.srv_bindings[0].second == 2u,
              "static_topo synth srv_bindings == {(0,2)}");
        Check(info.cbv_bindings.empty(), "static_topo synth excludes camera CBV b0");
        Check(info.const_prim_count.has_value() && *info.const_prim_count == 96u,
              "static_topo synth const_prim_count == 96");
        Check(info.max_verts == 64u, "static_topo synth max_verts == 64");
        Check(info.max_prims == 126u, "static_topo synth max_prims == 126");
        Check(!info.uses_group_id, "static_topo synth uses_group_id false");
    }

    // 2. UAV en el slice de topologia.
    {
        const std::string uavMs = ReplaceOnce(
            kSynthStaticMs, "%dx.types.ResBind { i32 2, i32 2, i32 0, i8 0 }",
            "%dx.types.ResBind { i32 2, i32 2, i32 0, i8 1 }");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(uavMs);
        Check(!info.eligible, "static_topo rejects UAV in slice");
        Check(info.blocker.has_value() && Contains(*info.blocker, "UAV"),
              "static_topo UAV blocker mentions UAV");
    }

    // 3. Payload de Amplification Shader.
    {
        const std::string asMs = ReplaceOnce(
            kSynthStaticMs, "!6 = !{!8, i32 64, i32 126, i32 2, i32 0}",
            "!6 = !{!8, i32 64, i32 126, i32 2, i32 16}");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(asMs);
        Check(!info.eligible, "static_topo rejects AS payload");
        Check(info.blocker.has_value() && Contains(*info.blocker, "payload"),
              "static_topo payload blocker mentions payload");
    }

    // 4. Topologia no-triangle (LINE).
    {
        const std::string lineMs = ReplaceOnce(
            kSynthStaticMs, "!6 = !{!8, i32 64, i32 126, i32 2, i32 0}",
            "!6 = !{!8, i32 64, i32 126, i32 1, i32 0}");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(lineMs);
        Check(!info.eligible, "static_topo rejects LINE topology");
        Check(info.blocker.has_value() && Contains(*info.blocker, "non-triangle"),
              "static_topo LINE blocker mentions non-triangle");
    }

    // 5. No es mesh shader.
    {
        const std::string asShader = ReplaceOnce(kSynthStaticMs, "!\"ms\"", "!\"as\"");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(asShader);
        Check(!info.eligible, "static_topo rejects non-MS shader");
        Check(info.blocker.has_value() && Contains(*info.blocker, "not a mesh shader"),
              "static_topo non-MS blocker");
    }

    // 6. getMeshPayload en el cuerpo.
    {
        const std::string payloadMs = ReplaceOnce(
            kSynthStaticMs, "  ret void\n",
            "  %pl = call i32 @dx.op.getMeshPayload.i32(i32 167)\n  ret void\n");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(payloadMs);
        Check(!info.eligible, "static_topo rejects getMeshPayload");
        Check(info.blocker.has_value() && Contains(*info.blocker, "payload"),
              "static_topo getMeshPayload blocker mentions payload");
    }

    // 7. Fixtures reales (opcionales; no fallar si no estan presentes).
    {
        static const char* kSamples[] = {"MeshletRender", "MeshletInstancing"};
        for (const char* sample : kSamples) {
            const std::string rel =
                std::string("samples_validation/run/") + sample + "/bin/MeshletMS.cso";
            const std::string path = FindExisting({
                std::string("build/") + rel,
                rel,
                std::string("build/verify_hito8b/t0_") + sample + "/bin/MeshletMS.cso",
                std::string("verify_hito8b/t0_") + sample + "/bin/MeshletMS.cso",
            });
            if (path.empty()) continue;
            const std::vector<uint8_t> bytes = ReadFileBytes(path);
            if (bytes.empty()) continue;
            const StaticTopologyInfo info = AnalyzeStaticTopologyEligibilityFromDxbc(bytes);
            Check(info.eligible, "static_topo sample eligible");
            Check(info.max_verts == 64u, "static_topo sample max_verts == 64");
            Check(info.max_prims == 126u, "static_topo sample max_prims == 126");
        }
    }
    {
        const std::string path = FindExisting({
            "build/hito6_prof/ms_game.dxil",
            "hito6_prof/ms_game.dxil",
            "build/lazy_evidence/ms_game.dxil",
            "lazy_evidence/ms_game.dxil",
            "build/bench/ref/refrun/ms_game.dxil",
            "bench/ref/refrun/ms_game.dxil",
        });
        if (!path.empty()) {
            const std::vector<uint8_t> bytes = ReadFileBytes(path);
            if (!bytes.empty()) {
                const StaticTopologyInfo info = AnalyzeStaticTopologyEligibilityFromDxbc(bytes);
                Check(info.eligible, "static_topo ms_game eligible");
                Check(info.srv_bindings.empty(), "static_topo ms_game srv_bindings empty");
                Check(info.cbv_bindings.empty(), "static_topo ms_game cbv_bindings empty");
                Check(info.uses_group_id, "static_topo ms_game uses_group_id");
                Check(!info.const_prim_count.has_value(),
                      "static_topo ms_game const_prim_count None");
                Check(info.max_verts == 64u, "static_topo ms_game max_verts == 64");
                Check(info.max_prims == 98u, "static_topo ms_game max_prims == 98");
            }
        }
    }
}

void TestConvertMsToVs() {
    using mh::dxil::ir::ConvertMsToVs;
    using mh::dxil::ir::VsConvertResult;

    // 1. max_verts potencia de 2 (64): lshr/and + ruta magica + DCE + phis.

    {
        const VsConvertResult res = ConvertMsToVs(kMsMagicLith, true);
        const std::string& ll = res.ll;
        Check(Contains(ll, "emu.fdiv:"), "VS contains emu.fdiv block");
        Check(Contains(ll, "emu.sdiv:"), "VS contains emu.sdiv block");
        Check(Contains(ll, "emu.djoin:"), "VS contains emu.djoin block");
        Check(Contains(ll, "rawBufferLoad.i32(i32 139, %dx.types.Handle %emu.args, i32 16,"),
              "VS loads packed magic divisors at offset 16");
        Check(Contains(ll, "%emu.g = lshr i32 %emu.vid, 6"),
              "max_verts=64 uses lshr by 6");
        Check(Contains(ll, "%emu.t = and i32 %emu.vid, 63"),
              "max_verts=64 uses and 63");
        Check(!Contains(ll, "udiv i32 %emu.vid"), "max_verts=64 emits no udiv vid");
        Check(!Contains(ll, "urem i32 %emu.vid"), "max_verts=64 emits no urem vid");
        Check(!Contains(ll, "%emu.q = udiv i32 %emu.g, %emu.dimx"),
              "old udiv path removed from fast block");
        Check(!Contains(ll, "%emu.cx = urem i32 %emu.g, %emu.dimx"),
              "old urem path removed from fast block");
        // DCE: %dead solo lo usaba emitIndices (eliminado).
        Check(!Contains(ll, "%dead"), "DCE removes dead instruction %dead");
        Check(!Contains(ll, "urem i32 %tid, 7"), "DCE removes dead urem");
        // Codigo vivo permanece (storeOutput, ret, phis y redireccion).
        Check(Contains(ll, "@dx.op.storeOutput.f32"), "VS keeps storeOutput calls");
        Check(Contains(ll, "ret void"), "VS keeps ret void");
        Check(Contains(ll, "%emu.cx = phi i32"), "VS keeps emu.cx phi");
        Check(Contains(ll, "%emu.cy = phi i32"), "VS keeps emu.cy phi");
        Check(Contains(ll, "%emu.cz = phi i32"), "VS keeps emu.cz phi");
        Check(Contains(ll, "[ 1, %emu.djoin ]"),
              "original phi incoming %0 redirected to %emu.djoin");
        Check(!Contains(ll, "[ 1, %0 ]"), "original phi no longer references %0");
        // Renombrado de etiquetas numericas para LLVM 3.7.
        Check(Contains(ll, "emu.l10:"), "numeric label 10 renamed to emu.l10");
        Check(Contains(ll, "emu.l12:"), "numeric label 12 renamed to emu.l12");
        Check(!Contains(ll, "; <label>:10"), "no unnamed numeric labels remain");
        Check(res.nan_sanitized, "sanitize=true marks nan_sanitized");

#ifdef MESH_HYBRID_TEST_WITH_DXIL
        // Ensamblado/validacion DXC del VS generado.
        {
            std::vector<uint8_t> blob;
            std::string err;
            const std::int32_t hr = mh::dxil::dxc::Assemble(ll, &blob, &err);
            if (hr != 0) {
                std::fprintf(stderr, "Assemble VS failed: 0x%08x %s\n",
                             static_cast<unsigned int>(hr), err.c_str());
            }
            Check(hr == 0 && !blob.empty(), "generated VS assembles/validates with DXC");
        }
#endif
    }

    // 2. max_verts no potencia de 2 (48): udiv/mul/sub.
    {
        const std::string ms48 = ReplaceOnce(
            kMsMagicLith, "!8 = !{!9, i32 64, i32 126, i32 2, i32 0}",
            "!8 = !{!9, i32 48, i32 126, i32 2, i32 0}");
        const VsConvertResult res = ConvertMsToVs(ms48, false);
        const std::string& ll = res.ll;
        Check(Contains(ll, "%emu.g = udiv i32 %emu.vid, 48"),
              "max_verts=48 uses udiv 48");
        Check(Contains(ll, "%emu.gm = mul i32 %emu.g, 48"),
              "max_verts=48 uses mul 48");
        Check(Contains(ll, "%emu.t = sub i32 %emu.vid, %emu.gm"),
              "max_verts=48 uses sub vid-gm");
        Check(!res.nan_sanitized, "sanitize=false does not mark nan_sanitized");
    }
}

// ---------------------------------------------------------------------------
// v0.10.9 Bloque 1: PS SV_Barycentrics sanitization
// ---------------------------------------------------------------------------
std::string PsSanitizeFixture(const std::string& extra_body, const std::string& input_extra,
                              long long flags) {
    std::string out;
    out += "%struct = type { i32 }\n";
    out += "define void @main() {\n";
    out += extra_body;
    out += "  ret void\n";
    out += "}\n";
    out += "!dx.shaderModel = !{!3}\n";
    out += "!dx.entryPoints = !{!5}\n";
    out += "!3 = !{!\"ps\", i32 6, i32 6}\n";
    out += "!5 = !{void ()* @main, !\"main\", !6, null, !14}\n";
    out += "!6 = !{!7, !11, null}\n";
    out += "!7 = !{!8" + input_extra + "}\n";
    out += "!8 = !{i32 0, !\"SV_Position\", i8 9, i8 3, !9, i8 2, i32 1, i8 4, i32 0, i8 0, !10}\n";
    out += "!9 = !{i32 0}\n";
    out += "!10 = !{i32 3, i32 15}\n";
    out += "!11 = !{!12}\n";
    out += "!12 = !{i32 0, !\"SV_Target\", i8 9, i8 16, !9, i8 0, i32 1, i8 4, i32 0, i8 0, !10}\n";
    out += "!14 = !{i32 0, i64 " + std::to_string(flags) + "}\n";
    return out;
}

const char* kPsBaryElem =
    "\n!15 = !{i32 1, !\"SV_Barycentrics\", i8 9, i8 28, !9, i8 2, i32 1, i8 3, i32 -1, i8 -1, null}\n";

void WriteU32Le(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    b[off] = static_cast<uint8_t>(v & 0xFFu);
    b[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    b[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    b[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void WriteU64Le(std::vector<uint8_t>& b, size_t off, uint64_t v) {
    WriteU32Le(b, off, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    WriteU32Le(b, off + 4, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFull));
}

std::vector<uint8_t> MakeDxbcSfi0(uint64_t flags) {
    std::vector<uint8_t> b(52, 0);
    b[0] = 'D';
    b[1] = 'X';
    b[2] = 'B';
    b[3] = 'C';
    WriteU32Le(b, 20, 1);   // version
    WriteU32Le(b, 24, 52);  // total_size
    WriteU32Le(b, 28, 1);   // part_count
    WriteU32Le(b, 32, 36);  // offset table[0]
    b[36] = 'S';
    b[37] = 'F';
    b[38] = 'I';
    b[39] = '0';
    WriteU32Le(b, 40, 8);  // part size
    WriteU64Le(b, 44, flags);
    return b;
}

void TestPsBarycentricsSynthetic() {
    using namespace mh::dxil;

    // Sin SV_Barycentrics -> NotBarycentric.
    {
        const std::string ll = PsSanitizeFixture("", "", 0);
        const PsBarycentricsLlResult r = SanitizePsBarycentricsLl(ll);
        Check(r.ok && r.status == PsBarycentricsStatus::NotBarycentric, "ps_bary none -> NotBarycentric");
        Check(r.ll == ll, "ps_bary none leaves ll untouched");
    }

    // SV_Barycentrics declarado pero no leido -> Sanitized + flag limpiado.
    {
        std::string ll = PsSanitizeFixture("", ", !15", kShaderFlagBarycentrics | 0x10);
        ll += kPsBaryElem;
        const PsBarycentricsLlResult r = SanitizePsBarycentricsLl(ll);
        Check(r.ok, "ps_bary unused ok");
        Check(r.status == PsBarycentricsStatus::Sanitized, "ps_bary unused -> Sanitized");
        Check(Contains(r.ll, "!7 = !{!8}"), "ps_bary unused input list keeps only SV_Position/other");
        Check(!Contains(r.ll, "!7 = !{!8, !15}"), "ps_bary unused removes !15 from input signature list");
        Check(Contains(r.ll, "!14 = !{i32 0, i64 16}"), "ps_bary unused flag 0x400000 cleared");
        Check(Contains(r.ll, "SV_Position"), "ps_bary unused keeps SV_Position");
        Check(Contains(r.ll, "SV_Target"), "ps_bary unused keeps SV_Target");
        const PsBarycentricsLlResult r2 = SanitizePsBarycentricsLl(r.ll);
        Check(r2.ok && r2.status == PsBarycentricsStatus::NotBarycentric, "ps_bary unused idempotent");
    }

    // loadInput de su id -> Used sin tocar.
    {
        std::string ll = PsSanitizeFixture(
            "  %b = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 0, i32 undef)\n", ", !15",
            kShaderFlagBarycentrics);
        ll += kPsBaryElem;
        const PsBarycentricsLlResult r = SanitizePsBarycentricsLl(ll);
        Check(r.ok && r.status == PsBarycentricsStatus::Used, "ps_bary loadInput -> Used");
        Check(r.ll == ll, "ps_bary Used leaves ll untouched");
    }

    // attributeAtVertex -> Used.
    {
        std::string ll = PsSanitizeFixture(
            "  %a = call float @dx.op.attributeAtVertex.f32(i32 4, i32 0, i32 0, i8 0, i32 0)\n", ", !15",
            kShaderFlagBarycentrics);
        ll += kPsBaryElem;
        const PsBarycentricsLlResult r = SanitizePsBarycentricsLl(ll);
        Check(r.ok && r.status == PsBarycentricsStatus::Used, "ps_bary attributeAtVertex -> Used");
    }

    // loadInput con id no literal -> Used conservador.
    {
        std::string ll = PsSanitizeFixture(
            "  %b = call float @dx.op.loadInput.f32(i32 4, i32 %id, i32 0, i8 0, i32 undef)\n", ", !15",
            kShaderFlagBarycentrics);
        ll += kPsBaryElem;
        const PsBarycentricsLlResult r = SanitizePsBarycentricsLl(ll);
        Check(r.ok && r.status == PsBarycentricsStatus::Used, "ps_bary non-literal loadInput -> Used");
    }

    // Case-insensitive y multiples elementos SV_Barycentrics no usados.
    {
        std::string ll = PsSanitizeFixture("", ", !15, !16", kShaderFlagBarycentrics | 0x8);
        ll += "\n!15 = !{i32 1, !\"sv_barycentrics\", i8 9, i8 28, !9, i8 2, i32 1, i8 3, i32 -1, i8 -1, null}\n";
        ll += "!16 = !{i32 2, !\"SV_BARYCENTRICS\", i8 9, i8 28, !9, i8 2, i32 1, i8 3, i32 -1, i8 -1, null}\n";
        const PsBarycentricsLlResult r = SanitizePsBarycentricsLl(ll);
        Check(r.ok && r.status == PsBarycentricsStatus::Sanitized, "ps_bary multi unused -> Sanitized");
        Check(Contains(r.ll, "!7 = !{!8}"), "ps_bary multi input list only !8");
        Check(!Contains(r.ll, "!{!8, !15"), "ps_bary multi removes !15");
        Check(Contains(r.ll, "!{i32 0, i64 8}"), "ps_bary multi clears flag 0x400000|0x8");
    }

    // Propiedades malformadas -> error sin mutar texto.
    {
        std::string ll = PsSanitizeFixture("", ", !15", kShaderFlagBarycentrics);
        ll += kPsBaryElem;
        const std::string missing_type0 = ReplaceOnce(ll, "!14 = !{i32 0, i64 ", "!14 = !{i32 7, i64 ");
        const PsBarycentricsLlResult r = SanitizePsBarycentricsLl(missing_type0);
        Check(!r.ok && !r.err.empty(), "ps_bary malformed flags type -> error");
        Check(r.ll == missing_type0, "ps_bary malformed leaves input intact");
        const std::string missing_props = ReplaceOnce(ll, "null, !14}", "null, null}");
        const PsBarycentricsLlResult r2 = SanitizePsBarycentricsLl(missing_props);
        Check(!r2.ok && !r2.err.empty(), "ps_bary missing props -> error");
    }

    // Entrada no valida -> error controlado de SanitizePsBarycentrics.
    {
        const PsBarycentricsResult bad = SanitizePsBarycentrics(std::vector<uint8_t>{});
        Check(!bad.ok && !bad.err.empty(), "SanitizePsBarycentrics invalid dxbc fails safely");
    }

    // Detector SFI0 sobre contenedor DXBC sintetico.
    {
        Check(!DxbcRequiresBarycentrics(MakeDxbcSfi0(0)), "dxbc sfi0 0 -> false");
        Check(!DxbcRequiresBarycentrics(MakeDxbcSfi0(0x400000ull)), "dxbc sfi0 0x400000 -> false");
        Check(DxbcRequiresBarycentrics(MakeDxbcSfi0(0x20000ull)), "dxbc sfi0 0x20000 -> true");
        Check(DxbcRequiresBarycentrics(MakeDxbcSfi0(0x06024002ull)), "dxbc sfi0 0x06024002 -> true");
        Check(!DxbcRequiresBarycentrics(MakeDxbcSfi0(0x06004002ull)), "dxbc sfi0 0x06004002 -> false");
        Check(!DxbcRequiresBarycentrics(std::vector<uint8_t>{}), "dxbc empty -> false");
        std::vector<uint8_t> trunc = MakeDxbcSfi0(0x20000ull);
        trunc.resize(48);
        Check(!DxbcRequiresBarycentrics(trunc), "dxbc truncated SFI0 -> false");
        std::vector<uint8_t> bad = MakeDxbcSfi0(0x20000ull);
        bad[0] = 'X';
        Check(!DxbcRequiresBarycentrics(bad), "dxbc bad magic -> false");
    }
}

bool LooksLikeDxcUnavailable(const std::string& err) {
    return Contains(err, "dxcompiler.dll unavailable") || Contains(err, "no dxcompiler.dll") ||
           Contains(err, "failed to load dxcompiler.dll") || Contains(err, "DxcCreateInstance") ||
           Contains(err, "without MESH_HYBRID_WITH_DXC") ||
           Contains(err, "exception loading dxcompiler.dll");
}

void TestPsBarycentricsDxc() {
    using namespace mh::dxil;
#if defined(MESH_HYBRID_TEST_WITH_DXIL) && defined(MESH_HYBRID_WITH_DXC)
    static const char* kPsUnused = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 bary : SV_Barycentrics; };
float4 main(PSIn i) : SV_Target { return float4(1, 0, 0, 1); }
)HLSL";
    static const char* kPsUsed = R"HLSL(
struct PSIn { float4 pos : SV_Position; float3 bary : SV_Barycentrics; };
float4 main(PSIn i) : SV_Target { return float4(i.bary, 1); }
)HLSL";

    std::vector<uint8_t> unusedBlob;
    std::string err;
    std::int32_t hr = dxc::CompileHlsl(kPsUnused, L"ps_6_6", &unusedBlob, &err);
    if (hr != 0) {
        if (LooksLikeDxcUnavailable(err)) {
            std::printf("test_hito9_dxil: SKIP ps_barycentrics dxc (%s)\n", err.c_str());
            return;
        }
        Check(false, ("DXC compile PS unused failed: " + err).c_str());
        return;
    }
    Check(!unusedBlob.empty(), "DXC ps unused blob nonempty");
    Check(DxbcRequiresBarycentrics(unusedBlob), "DXC ps_6_6 unused requires barycentrics before");
    const PsBarycentricsResult san = SanitizePsBarycentrics(unusedBlob);
    Check(san.ok, ("SanitizePsBarycentrics unused ok: " + san.err).c_str());
    Check(san.status == PsBarycentricsStatus::Sanitized, "DXC ps unused -> Sanitized");
    Check(!DxbcRequiresBarycentrics(san.bytes), "DXC ps unused requires barycentrics false after");
    {
        std::string ll2;
        std::string derr;
        const std::int32_t dhr = dxc::Disassemble(san.bytes, &ll2, &derr);
        Check(dhr == 0 && !ll2.empty(), "DXC sanitized PS disassembles");
        Check(!Contains(ll2, "SV_Barycentrics"), "DXC sanitized PS no SV_Barycentrics in LL");
        std::vector<uint8_t> reblob;
        std::string aerr;
        const std::int32_t ahr = dxc::Assemble(ll2, &reblob, &aerr);
        Check(ahr == 0 && !reblob.empty(), "DXC sanitized PS assembles/validates");
    }
    {
        const PsBarycentricsResult again = SanitizePsBarycentrics(san.bytes);
        Check(again.ok && again.status == PsBarycentricsStatus::NotBarycentric,
              "DXC sanitized PS idempotent NotBarycentric");
    }

    std::vector<uint8_t> usedBlob;
    err.clear();
    hr = dxc::CompileHlsl(kPsUsed, L"ps_6_6", &usedBlob, &err);
    if (hr != 0) {
        if (LooksLikeDxcUnavailable(err)) {
            std::printf("test_hito9_dxil: SKIP ps_barycentrics dxc used (%s)\n", err.c_str());
            return;
        }
        Check(false, ("DXC compile PS used failed: " + err).c_str());
        return;
    }
    Check(DxbcRequiresBarycentrics(usedBlob), "DXC ps_6_6 used requires barycentrics");
    const PsBarycentricsResult used = SanitizePsBarycentrics(usedBlob);
    Check(used.ok && used.status == PsBarycentricsStatus::Used, "DXC ps used -> Used");
    Check(used.bytes == usedBlob, "DXC ps used returns original bytes");
#else
    std::printf("test_hito9_dxil: SKIP ps_barycentrics dxc (sin MESH_HYBRID_WITH_DXC)\n");
#endif
}

// ---------------------------------------------------------------------------
// v0.10.9 Bloque 2: MS primbound + SV_CullPrimitive
// ---------------------------------------------------------------------------
const char* kMsTri = R"IR(
%struct.Payload = type { [4 x i32], float }
define void @main() {
  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)
  call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 0, float 1.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 1, float 2.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 2, float 3.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 3, float 1.0, i32 %tid)
  call void @dx.op.emitIndices(i32 169, i32 0, i32 0, i32 1, i32 2)
  ret void
}
declare i32 @dx.op.threadIdInGroup.i32(i32, i32)
declare void @dx.op.setMeshOutputCounts(i32, i32, i32)
declare void @dx.op.storeVertexOutput.f32(i32, i32, i32, i8, float, i32)
declare void @dx.op.emitIndices(i32, i32, i32, i32, i32)
!dx.shaderModel = !{!3}
!dx.entryPoints = !{!5}
!3 = !{!"ms", i32 6, i32 5}
!5 = !{void ()* @main, !"main", !6, null, !13}
!6 = !{null, !7, null}
!7 = !{!8}
!8 = !{i32 0, !"SV_Position", i8 9, i8 3, !9, i8 4, i32 1, i8 4, i32 0, i8 0, !10}
!9 = !{i32 0}
!10 = !{i32 3, i32 15}
!13 = !{i32 0, i64 0, i32 9, !14}
!14 = !{!15, i32 64, i32 126, i32 2, i32 0}
!15 = !{i32 128, i32 1, i32 1}
)IR";

const char* kMsTriDynCounts = R"IR(
define void @main() {
  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)
  %p = and i32 %tid, 7
  call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 %p)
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
!dx.shaderModel = !{!3}
!dx.entryPoints = !{!5}
!3 = !{!"ms", i32 6, i32 5}
!5 = !{void ()* @main, !"main", !6, null, !13}
!6 = !{null, !7, null}
!7 = !{!8}
!8 = !{i32 0, !"SV_Position", i8 9, i8 3, !9, i8 4, i32 1, i8 4, i32 0, i8 0, !10}
!9 = !{i32 0}
!10 = !{i32 3, i32 15}
!13 = !{i32 0, i64 0, i32 9, !14}
!14 = !{!15, i32 64, i32 126, i32 2, i32 0}
!15 = !{i32 128, i32 1, i32 1}
)IR";

const char* kMsCullTri = R"IR(
define void @main() {
  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)
  %gid = call i32 @dx.op.groupId.i32(i32 94, i32 0)
  call void @dx.op.setMeshOutputCounts(i32 168, i32 3, i32 1)
  %c = and i32 %gid, 1
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 0, float 1.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 1, float 2.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 2, float 3.0, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 3, float 1.0, i32 %tid)
  call void @dx.op.emitIndices(i32 169, i32 0, i32 0, i32 1, i32 2)
  call void @dx.op.storePrimitiveOutput.i32(i32 172, i32 0, i32 0, i8 0, i32 %c, i32 0)
  ret void
}
declare i32 @dx.op.threadIdInGroup.i32(i32, i32)
declare i32 @dx.op.groupId.i32(i32, i32)
declare void @dx.op.setMeshOutputCounts(i32, i32, i32)
declare void @dx.op.storeVertexOutput.f32(i32, i32, i32, i8, float, i32)
declare void @dx.op.emitIndices(i32, i32, i32, i32, i32)
declare void @dx.op.storePrimitiveOutput.i32(i32, i32, i32, i8, i32, i32)
!dx.shaderModel = !{!3}
!dx.entryPoints = !{!5}
!3 = !{!"ms", i32 6, i32 5}
!5 = !{void ()* @main, !"main", !6, null, !13}
!6 = !{null, !7, !11}
!7 = !{!8}
!8 = !{i32 0, !"SV_Position", i8 9, i8 3, !9, i8 4, i32 1, i8 4, i32 0, i8 0, !10}
!9 = !{i32 0}
!10 = !{i32 3, i32 15}
!11 = !{!12}
!12 = !{i32 0, !"SV_CullPrimitive", i8 1, i8 30, !9, i8 1, i32 1, i8 1, i32 -1, i8 -1, !14}
!14 = !{i32 3, i32 1}
!13 = !{i32 0, i64 0, i32 9, !15}
!15 = !{!16, i32 3, i32 1, i32 2, i32 0}
!16 = !{i32 32, i32 1, i32 1}
)IR";

std::size_t LinePos(const std::string& ll, const std::string& needle) {
    const std::size_t pos = ll.find(needle);
    return pos == std::string::npos ? static_cast<std::size_t>(-1) : pos;
}

std::string LhsOf(const std::string& line) {
    const std::size_t eq = line.find(" = ");
    if (eq == std::string::npos) return std::string();
    std::size_t a = 0;
    std::size_t b = eq;
    while (a < b && (line[a] == ' ' || line[a] == '\t')) ++a;
    while (b > a && (line[b - 1] == ' ' || line[b - 1] == '\t')) --b;
    return line.substr(a, b - a);
}

template <class Fn>
bool ThrowsIr(Fn fn, std::string* msg = nullptr) {
    try {
        fn();
    } catch (const mh::dxil::ir::IrError& e) {
        if (msg) *msg = e.what();
        return true;
    } catch (const std::exception& e) {
        if (msg) *msg = e.what();
        return true;
    }
    return false;
}

void TestConvertMsTailAndCull() {
    using namespace mh::dxil::ir;

    // 1. MS_TRI fallback: fill inicial completo + tail fill + barriers.
    {
        const MsConvertResult res = ConvertMs(kMsTri, nullptr, false);
        Check(res.meta.tail_fill, "ms_tri fallback tail_fill");
        Check(Contains(res.ll, "%emu.primbound = alloca i32, align 4"), "ms primbound alloca");
        Check(Contains(res.ll, "store i32 126, i32* %emu.primbound, align 4"),
              "ms primbound init max_prims");
        Check(Contains(res.ll, "%emu.pfp0"), "ms initial fill emitted even with tail_fill");
        Check(Contains(res.ll, "and i1 %emu.ok, %emu.pfin0"), "ms initial fill guarded by ok");
        Check(Contains(res.ll, "%emu.tfp0"), "ms tail fill emitted");
        Check(Contains(res.ll, "and i1 %emu.ok, %emu.tfk0"), "ms tail fill guarded by ok/max_prims");
        const std::size_t gv = LinePos(res.ll, "%emu.gv = mul i32");
        const std::size_t ib = LinePos(res.ll, "%emu.ib = select i1 %emu.ok");
        const std::size_t pf = LinePos(res.ll, "%emu.pfp0 = add i32");
        const std::size_t tf = LinePos(res.ll, "%emu.tfp0 = add i32");
        Check(gv != std::string::npos && ib != std::string::npos && pf != std::string::npos &&
                  tf != std::string::npos,
              "ms fills present");
        Check(gv < pf && ib < pf && pf < tf, "ms globals defined before fills");
        const std::size_t bar = LinePos(res.ll, "barrier(i32 80, i32 3)");
        Check(bar != std::string::npos && pf < bar, "ms barrier after initial fill");
        Check(!Contains(res.ll, "storePrimitiveOutput"), "ms_tri no storePrimitiveOutput");
    }

    // 2. R16 direct: mismo cobertura con fill degenerado i16.
    {
        const MsConvertResult res = ConvertMs(kMsTri, nullptr, true, 0, false, false, 2);
        Check(res.meta.tail_fill, "ms r16 direct tail_fill");
        Check(Contains(res.ll, "%emu.pfp0"), "ms r16 direct pfp");
        Check(Contains(res.ll, "%emu.tfp0"), "ms r16 direct tfp");
        Check(Contains(res.ll, "i16 %emu.gv16"), "ms r16 direct gv16");
    }

    // 3. Compacted: sin fills; atomic append con lane_ok y bound.
    {
        const MsConvertResult res =
            ConvertMs(kMsTriDynCounts, nullptr, true, 0, false, true, 2);
        Check(res.meta.compacted && !res.meta.tail_fill, "ms compacted no tail_fill");
        Check(!Contains(res.ll, "%emu.pfp0"), "ms compacted no pfp");
        Check(!Contains(res.ll, "%emu.tfp0"), "ms compacted no tfp");
        Check(Contains(res.ll, "store i32 %p, i32* %emu.primbound, align 4"),
              "ms compacted primbound store %p");
        const std::string boundLine = [&]() {
            const std::size_t p = res.ll.find("= load i32, i32* %emu.primbound");
            if (p == std::string::npos) return std::string();
            const std::size_t nl = res.ll.rfind('\n', p);
            const std::size_t lineStart = nl == std::string::npos ? 0 : nl + 1;
            const std::size_t end = res.ll.find('\n', p);
            return res.ll.substr(lineStart, end == std::string::npos ? std::string::npos : end - lineStart);
        }();
        Check(!boundLine.empty(), "ms compacted primbound load present");
        const std::string bound = LhsOf(boundLine);
        Check(!bound.empty(), "ms compacted bound lhs");
        Check(res.ll.find("= icmp ult i32 %tid, " + bound) != std::string::npos,
              "ms compacted lane_bnd uses primbound");
        Check(res.ll.find("= icmp ult i32 %tid, 126") != std::string::npos,
              "ms compacted lane_max uses max_prims");
        Check(!Contains(res.ll, "waveAllOp(i32 135, i1 true)"),
              "ms compacted waveAllOp counts only eligible lanes");
        const std::size_t allPos = res.ll.find("waveAllOp(i32 135, i1 ");
        Check(allPos != std::string::npos, "ms compacted waveAllOp present");
        const std::size_t predStart = res.ll.find("i1 ", allPos);
        const std::size_t predEnd = res.ll.find(')', predStart);
        const std::string laneOk =
            (predStart == std::string::npos || predEnd == std::string::npos)
                ? std::string()
                : res.ll.substr(predStart + 3, predEnd - (predStart + 3));
        Check(!laneOk.empty() && laneOk != "true", "ms compacted lane_ok predicate parsed");
        Check(Contains(res.ll, "wavePrefixOp(i32 136, i1 true)"), "ms compacted lead prefix true");
        Check(Contains(res.ll, "wavePrefixOp(i32 136, i1 " + laneOk + ")"),
              "ms compacted rank prefix uses lane_ok");
        std::string slotOk;
        {
            const std::string needle = "= and i1 " + laneOk + ", ";
            const std::size_t pos = res.ll.find(needle);
            if (pos != std::string::npos) {
                const std::size_t nl = res.ll.rfind('\n', pos);
                const std::size_t start = nl == std::string::npos ? 0 : nl + 1;
                const std::size_t end = res.ll.find('\n', pos);
                slotOk = LhsOf(res.ll.substr(start, end == std::string::npos ? std::string::npos : end - start));
            }
        }
        Check(!slotOk.empty(), "ms compacted slot_ok gate uses lane_ok");
        Check(!slotOk.empty() && res.ll.find("= select i1 " + slotOk + ", ") != std::string::npos &&
                  Contains(res.ll, std::to_string(mh::dxil::kTrashOffset)),
              "ms compacted slot_ok + TRASH guard select");
    }

    // 4. No-tail-fill (dos setMeshOutputCounts): fill inicial completo, sin tf.
    {
        const std::string dup = ReplaceOnce(
            kMsTri, "call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)\n",
            "call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)\n"
            "call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)\n");
        const MsConvertResult res = ConvertMs(dup, nullptr, false);
        Check(!res.meta.tail_fill, "ms dup counts !tail_fill");
        Check(Contains(res.ll, "%emu.pfp0"), "ms dup counts initial fill");
        Check(!Contains(res.ll, "%emu.tfp0"), "ms dup counts no tail fill");
        const std::size_t gv = LinePos(res.ll, "%emu.gv = mul i32");
        const std::size_t pf = LinePos(res.ll, "%emu.pfp0 = add i32");
        const std::size_t bar = LinePos(res.ll, "barrier(i32 80, i32 3)");
        Check(gv < pf && pf < bar, "ms dup counts fill before barrier");
    }

    // 5. emitIndices con p >= actual_prims se redirige a TRASH.
    {
        const std::string src = ReplaceOnce(
            ReplaceOnce(kMsTriDynCounts, "call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 %p)",
                        "call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 5)"),
            "call void @dx.op.emitIndices(i32 169, i32 %tid, i32 0, i32 1, i32 2)",
            "call void @dx.op.emitIndices(i32 169, i32 100, i32 0, i32 1, i32 2)");
        const MsConvertResult res = ConvertMs(src, nullptr, false);
        Check(Contains(res.ll, "store i32 5, i32* %emu.primbound, align 4"),
              "ms emit bound store 5");
        Check(Contains(res.ll, "= icmp ult i32 100, 126"), "ms emit check p < max_prims");
        const std::string boundLine = [&]() {
            const std::size_t p = res.ll.find("= load i32, i32* %emu.primbound");
            if (p == std::string::npos) return std::string();
            const std::size_t nl = res.ll.rfind('\n', p);
            const std::size_t lineStart = nl == std::string::npos ? 0 : nl + 1;
            const std::size_t end = res.ll.find('\n', p);
            return res.ll.substr(lineStart, end == std::string::npos ? std::string::npos : end - lineStart);
        }();
        const std::string bound = LhsOf(boundLine);
        Check(!bound.empty() && res.ll.find("= icmp ult i32 100, " + bound) != std::string::npos,
              "ms emit check p < primbound");
        const std::size_t setPos = LinePos(res.ll, "store i32 5, i32* %emu.primbound");
        const std::size_t loadPos = LinePos(res.ll, "= load i32, i32* %emu.primbound");
        Check(setPos != std::string::npos && loadPos != std::string::npos && setPos < loadPos,
              "ms primbound store before load");
        Check(Contains(res.ll, "%emu.pfp0") && Contains(res.ll, "%emu.tfp0"),
              "ms emit guards keep fills");
    }

    // 6. SV_CullPrimitive: flags groupshared + epilogo que degenera culled.
    {
        const MsConvertResult res = ConvertMs(kMsCullTri, nullptr, false);
        Check(Contains(res.ll, "@emu.cullflags = external addrspace(3) global [2 x i32], align 4"),
              "ms cull groupshared global [2 x i32]");
        Check(!Contains(res.ll, "storePrimitiveOutput"), "ms cull removes storePrimitiveOutput");
        Check(Contains(res.ll, "addrspace(3)*"), "ms cull groupshared use");
        Check(Contains(res.ll, "load i32, i32 addrspace(3)*"), "ms cull flags load");
        Check(Contains(res.ll, "emu.cf_epi:"), "ms cull epilogue label");
        Check(Contains(res.ll, "br label %emu.cf_epi"), "ms cull ret redirected to epilogue");
        Check(Contains(res.ll, "call void @dx.op.barrier(i32 80, i32 11)"),
              "ms cull barrier mode 11");
        Check(Contains(res.ll, "%emu.pfp0") && Contains(res.ll, "%emu.tfp0"),
              "ms cull initial+tail fills present");
    }

    // 7. Rechazos deterministas.
    {
        using namespace mh::dxil;
        const std::string other = ReplaceOnce(kMsCullTri, "SV_CullPrimitive", "TEXCOORD");
        std::string msg;
        Check(ThrowsIr([&]() { ConvertMs(other, nullptr, false); }, &msg) &&
                  Contains(msg, "per-primitive outputs other than SV_CullPrimitive"),
              "ms cull rejects non-SV_CullPrimitive prim output");
        msg.clear();
        Check(ThrowsIr([&]() { ConvertMs(kMsCullTri, nullptr, true, 0, false, true, 2); }, &msg) &&
                  Contains(msg, "SV_CullPrimitive with compacted mode"),
              "ms cull rejects compacted mode");
        const std::string wrongId = ReplaceOnce(
            kMsCullTri, "storePrimitiveOutput.i32(i32 172, i32 0, i32 0,", "storePrimitiveOutput.i32(i32 172, i32 1, i32 0,");
        msg.clear();
        Check(ThrowsIr([&]() { ConvertMs(wrongId, nullptr, false); }, &msg) &&
                  Contains(msg, "non-SV_CullPrimitive signature id"),
              "ms cull rejects wrong signature id");
        const std::string badTy = ReplaceOnce(
            kMsCullTri, "i8 0, i32 %c, i32 0", "i8 0, float 1.000000e+00, i32 0");
        msg.clear();
        Check(ThrowsIr([&]() { ConvertMs(badTy, nullptr, false); }, &msg) &&
                  Contains(msg, "unsupported SV_CullPrimitive value type"),
              "ms cull rejects float value type");
        msg.clear();
        Check(ThrowsIr([&]() { ConvertMsToVs(kMsCullTri, false); }, &msg) &&
                  Contains(msg, "storePrimitiveOutput in VS mode"),
              "ms cull VS rejects storePrimitiveOutput");
        const auto blocker = VsModeBlocker(kMsCullTri);
        Check(blocker.has_value() && Contains(*blocker, "per-primitive outputs"),
              "ms cull vs_mode_blocker per-primitive outputs");
        const PullVsEligibility pvs = AnalyzePullVsEligibility(kMsCullTri);
        Check(!pvs.eligible && pvs.blocker.has_value() &&
                  (Contains(*pvs.blocker, "per-primitive outputs") ||
                   Contains(*pvs.blocker, "storePrimitiveOutput")),
              "ms cull pull_vs rejects storePrimitiveOutput");
    }
}

void TestConvertMsDxc() {
    using namespace mh::dxil::ir;
#if defined(MESH_HYBRID_TEST_WITH_DXIL) && defined(MESH_HYBRID_WITH_DXC)
    static const char* kMsCullHlsl = R"HLSL(
struct VSOut { float4 pos : SV_Position; };
struct PrimOut { bool cull : SV_CullPrimitive; };
[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID,
          out vertices VSOut verts[3], out indices uint3 tris[1], out primitives PrimOut prims[1]) {
    SetMeshOutputCounts(3, 1);
    verts[tid.x].pos = float4(tid.x, 0, 0, 1);
    tris[0] = uint3(0, 1, 2);
    prims[0].cull = (gid.x & 1) != 0;
}
)HLSL";
    std::vector<uint8_t> blob;
    std::string err;
    const std::int32_t hr = mh::dxil::dxc::CompileHlsl(kMsCullHlsl, L"ms_6_6", &blob, &err);
    if (hr != 0) {
        if (LooksLikeDxcUnavailable(err)) {
            std::printf("test_hito9_dxil: SKIP ms_cull dxc (%s)\n", err.c_str());
            return;
        }
        Check(false, ("DXC compile MS cull failed: " + err).c_str());
        return;
    }
    std::string ll;
    std::string derr;
    const std::int32_t dhr = mh::dxil::dxc::Disassemble(blob, &ll, &derr);
    Check(dhr == 0 && !ll.empty(), "DXC MS cull disassembles");
    if (dhr == 0) {
        const MsConvertResult res = ConvertMs(ll, nullptr, false);
        Check(Contains(res.ll, "@emu.cullflags = external addrspace(3) global [2 x i32], align 4"),
              "DXC MS cull groupshared global");
        Check(!Contains(res.ll, "storePrimitiveOutput"), "DXC MS cull removes storePrimitiveOutput");
        Check(Contains(res.ll, "emu.cf_epi:"), "DXC MS cull epilogue");
        Check(Contains(res.ll, "barrier(i32 80, i32 11)"), "DXC MS cull barrier 11");
        Check(Contains(res.ll, "%emu.primbound = alloca i32, align 4"),
              "DXC MS cull primbound");
        Check(Contains(res.ll, "%emu.pfp0"), "DXC MS cull initial fill");
        Check(Contains(res.ll, "%emu.tfp0"), "DXC MS cull tail fill");
        Check(!Contains(res.ll, "storePrimitiveOutput"), "DXC MS cull no storePrimitiveOutput op");
        std::string err2;
        Check(mh::dxil::dxc::Assemble(res.ll, nullptr, &err2) == 0,
              ("DXC MS cull converted CS assembles/validates: " + err2).c_str());
    }
#else
    std::printf("test_hito9_dxil: SKIP ms_cull dxc (sin MESH_HYBRID_WITH_DXC)\n");
#endif
}

}  // namespace

int test_hito9_dxil_main() {
    g_failures = 0;
    TestStaticTopo();
    TestConvertMsToVs();
    TestPsBarycentricsSynthetic();
    TestPsBarycentricsDxc();
    TestConvertMsTailAndCull();
    TestConvertMsDxc();
    if (g_failures == 0) {
        std::printf("test_hito9_dxil: OK\n");
    }
    return g_failures;
}
