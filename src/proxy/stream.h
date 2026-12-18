// Parseo en solo-lectura de D3D12_PIPELINE_STATE_STREAM_DESC y captura de la
// disposicion de parametros de root signature desde las llamadas de serialize.
// Patron copiado de refs/MeshEmu/proxy/proxy.cpp:414-501 y
// refs/SCSKiller/proxy/proxy.cpp:770-831 (tabla tipo -> {sizeof, align}).
#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mh {

// Tamanio total del subobjeto en el stream (struct CD3DX12 alineado a puntero).
size_t SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t);

// Layout identico a `struct alignas(void*) { type; T inner; }` (patron de
// refs/MeshEmu/proxy/proxy.cpp:415), pero sin `alignas` en la struct para
// evitar C4324: el tamano se redondea a 8 en SubObjSizeOf<T>() y el offset de
// `inner` conserva la alineacion natural de T (4 para UINT, 8 para punteros).
template <typename T>
struct SubObj {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T inner;
};

template <typename T>
constexpr size_t SubObjSizeOf() {
    static_assert(alignof(T) <= 8, "SubObj soporta tipos con alineacion <= 8");
    return (sizeof(SubObj<T>) + 7u) & ~size_t(7u);
}

struct StreamItem {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    const char* ptr;
    size_t size;
};

// Vista de solo lectura del stream; nunca modifica el desc ni el buffer.
struct StreamView {
    const char* base = nullptr;
    size_t total = 0;
    bool ok = true;
    std::vector<StreamItem> items;

    StreamView() = default;
    explicit StreamView(const D3D12_PIPELINE_STATE_STREAM_DESC* d);

    const StreamItem* find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) const;
    const D3D12_SHADER_BYTECODE* shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) const;
    ID3D12RootSignature* rootSignature() const;
};

// ---------------------------------------------------------------------------
// Layout de root signature (para resolver space/slot de cada root param y de
// las descriptor tables). Se captura de las llamadas D3D12Serialize*RootSignature
// (API publica documentada), indexado por SHA-256 del blob serializado.
// ---------------------------------------------------------------------------
struct RangeRec {
    D3D12_DESCRIPTOR_RANGE_TYPE type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    UINT baseRegister = 0;
    UINT numDescriptors = 0;  // UINT_MAX (-1) = sin limite
    UINT space = 0;
};

struct ParamRec {
    D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    UINT shaderRegister = 0;
    UINT space = 0;
    UINT numDwords = 0;  // solo 32BIT_CONSTANTS
    std::vector<RangeRec> ranges;
};

using RsLayout = std::vector<ParamRec>;

// Devuelven false si el desc es nulo o contiene tipos/rangos no validos.
bool CaptureRsLayout(const D3D12_ROOT_SIGNATURE_DESC& d, RsLayout& out);
bool CaptureRsLayout(const D3D12_ROOT_SIGNATURE_DESC1& d, RsLayout& out);
bool CaptureRsLayout(const D3D12_ROOT_SIGNATURE_DESC2& d, RsLayout& out);
bool CaptureRsLayout(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& d, RsLayout& out);

}  // namespace mh
