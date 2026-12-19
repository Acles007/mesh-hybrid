// src/dxil/llvm_ir.h — porte C++ de refs/MeshEmu/converter/convert.py (ABI v10)
// + refs/MeshEmu/conv/src/ir.rs, con saneamiento NaN/Inf obligatorio.
// Hito 5B (ABI 11): FAST compacted con indices R16/R32 y args DrawIndexed por
// grupo (wave ops + atomicAdd unico por wave).
// Interno de mesh_dxil (no forma parte del contrato público).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace mh::dxil::ir {

struct IrError : std::runtime_error {
    explicit IrError(const std::string& msg) : std::runtime_error(msg) {}
};

struct SigElem {
    long long id = 0;
    std::string name;
    long long comp = 0;
    std::vector<long long> sem_idx;
    long long kind = 0;
    long long interp = 0;
    long long rows = 0;
    long long cols = 0;
    long long start_row = 0;
    long long start_col = 0;
};

struct MsInfo {
    std::string kind;
    long long sm_major = 0;
    long long sm_minor = 0;
    long long ntx = 0, nty = 0, ntz = 0;
    long long max_verts = 0;
    long long max_prims = 0;
    long long topology_raw = 0;   // 2 = triangle en metadata DXIL
    bool triangle = false;
    long long shader_flags = 0;
    bool has_native16_types = false;
};

struct Meta {
    long long max_verts = 0;
    long long max_prims = 0;
    long long vertex_bytes = 0;
    long long max_groups = 0;
    long long idx_region = 0;
    std::map<long long, long long> layout;
    bool tail_fill = false;
    bool compacted = false;
    long long index_size = 4;  // tamano del indice de salida en scratch (ABI 11)
};

struct MsConvertResult {
    std::string ll;
    Meta meta;
    std::vector<SigElem> outputs;
    bool nan_sanitized = false;
};

struct VsConvertResult {
    std::string ll;
    bool nan_sanitized = false;
};

// Helpers de metadata/LLVM text.
MsInfo ParseMsInfo(const std::string& ms_ll);
std::vector<SigElem> ParsePsInputs(const std::string& ps_ll);
bool HasNative16Types(const std::string& ll);

std::string LowerNative16(const std::string& ll);
std::optional<std::string> VsModeBlocker(const std::string& ms_ll);
// sanitize_nan=false omite las comprobaciones/selects de finitud en los
// storeVertexOutput (solo usado por la variante FAST NanFreeFast verificada).
VsConvertResult ConvertMsToVs(const std::string& ms_ll, bool sanitize_nan = true);
// compacted=true (solo index_only): ruta FAST ABI 11 con indices R16/R32
// compactados (sin relleno degenerado) y argumentos DrawIndexed por grupo.
MsConvertResult ConvertMs(const std::string& ms_ll, const std::vector<SigElem>* ps_inputs,
                          bool index_only, long long max_prims_override = 0,
                          bool sanitize_nan = true, bool compacted = false,
                          int index_size = 4);
std::string GenVs(const Meta& meta, const std::vector<SigElem>& ms_outputs,
                  const std::vector<SigElem>* ps_inputs);
std::vector<std::string> CheckLinkage(const std::string& vs_ll, const std::string& ps_ll);
bool CountsCanExceedPrims(const std::string& ms_ll, long long bound_prims, long long declared_max_prims);

}  // namespace mh::dxil::ir
