// src/dxil/ps_sanitize.h — Sanitizado de SV_Barycentrics no usado en pixel
// shaders para dispositivos sin soporte de barycentrics (paridad con
// refs/mesh-hybrid-rs/crates/mh-dxil/src/ps_sanitize.rs, v0.10.9 Bloque 1).
//
// DXC declara el input SV_Barycentrics y activa el flag de shader 0x0040_0000
// (SFI0 0x0002_0000) aunque el cuerpo del PS no lo lea; el runtime rechaza el
// CreatePixelShader en hardware sin BarycentricsSupported. Este modulo elimina
// el/los elementos SV_Barycentrics no usados de la input signature del entry
// point y limpia el bit de flags de la metadata de propiedades, dejando el
// resto del IR/metadatos intacto.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mh::dxil {

// Flag de shader en la metadata de propiedades (!dx.entryPoints -> eitem[4]).
inline constexpr long long kShaderFlagBarycentrics = 0x00400000LL;
// D3D_SHADER_REQUIRES_BARYCENTRICS en el chunk SFI0 del contenedor DXBC.
inline constexpr uint64_t kSfi0RequiresBarycentrics = 0x00020000ULL;

enum class PsBarycentricsStatus {
    // El PS no declara ningun input SV_Barycentrics.
    NotBarycentric,
    // Declara SV_Barycentrics y el shader lo lee (loadInput de su id,
    // loadInput con id no literal, o attributeAtVertex): no se toca.
    Used,
    // Eliminado(s) el/los SV_Barycentrics no usados y limpiado el flag.
    Sanitized,
};

// Resultado del sanitizado sobre texto LLVM 3.7. En error (IR malformado)
// ok=false, err describe el fallo y ll conserva la entrada sin mutar.
// En NotBarycentric/Used ok=true y ll == entrada.
struct PsBarycentricsLlResult {
    PsBarycentricsStatus status = PsBarycentricsStatus::NotBarycentric;
    bool ok = false;
    std::string ll;
    std::string err;
};

// Resultado del pipeline completo DXBC -> LL -> sanitize -> assemble+validate.
// NotBarycentric/Used devuelven ok=true con bytes == entrada. Sanitized devuelve
// ok=true y bytes con el DXBC re-ensamblado/validado; si assemble/validate
// falla, ok=false con err y bytes vacio.
struct PsBarycentricsResult {
    PsBarycentricsStatus status = PsBarycentricsStatus::NotBarycentric;
    bool ok = false;
    std::vector<uint8_t> bytes;
    std::string err;
};

// Detecta el requisito SV_Barycentrics en un contenedor DXBC leyendo el bit
// 0x0002_0000 del chunk SFI0. Cualquier parseo fallido (contenedor malformado,
// sin SFI0, chunk corto) devuelve false sin lanzar.
bool DxbcRequiresBarycentrics(const std::vector<uint8_t>& dxbc) noexcept;

// Sanitiza el texto LLVM IR 3.7 de un PS. Nunca lanza; errores -> ok=false.
PsBarycentricsLlResult SanitizePsBarycentricsLl(const std::string& ps_ll) noexcept;

// Pipeline de conveniencia con DXC COM (dxc_com): disassemble -> sanitize ->
// assemble+validate. Nunca lanza. Si DXC no esta disponible devuelve ok=false
// con err.
PsBarycentricsResult SanitizePsBarycentrics(const std::vector<uint8_t>& dxbc) noexcept;

}  // namespace mh::dxil
