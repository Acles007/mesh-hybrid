// src/dxil/dxc_com.cpp — carga de dxcompiler.dll/dxil.dll por COM desde el
// directorio del modulo (con fallback LoadLibraryW("dxcompiler.dll")).
#include "dxc_com.h"

#include <windows.h>
#include <unknwn.h>
#include <objidl.h>
#include <oaidl.h>

#include <cstdio>
#include <mutex>

#ifdef MESH_HYBRID_WITH_DXC
#include <dxcapi.h>
#endif

namespace mh::dxil::dxc {
namespace {

constexpr std::int32_t kHrFail = static_cast<std::int32_t>(0x80004005L);

std::string FormatHr(std::int32_t hr) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%08x", static_cast<unsigned int>(hr));
    return buf;
}

#ifdef MESH_HYBRID_WITH_DXC

template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    ~Com() {
        if (p) p->Release();
    }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    T* operator->() const { return p; }
    T* get() const { return p; }
    T** put() { return &p; }
    void reset() {
        if (p) {
            p->Release();
            p = nullptr;
        }
    }
};

std::wstring ModuleDir() {
    HMODULE self = nullptr;
    wchar_t buf[32768];
    DWORD n = 0;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(reinterpret_cast<const void*>(&ModuleDir)), &self) &&
        self) {
        n = GetModuleFileNameW(self, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    }
    if (n == 0) n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0) return L"";
    std::wstring s(buf, n);
    size_t slash = s.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return L"";
    return s.substr(0, slash);
}

struct DxcModules {
    HMODULE comp = nullptr;
    HMODULE dxil = nullptr;
    DxcCreateInstanceProc create_comp = nullptr;
    DxcCreateInstanceProc create_dxil = nullptr;
    bool loaded = false;
    std::string err;
};

std::once_flag g_loadOnce;
DxcModules g_mods;

void LoadModules() {
    try {
        const std::wstring dir = ModuleDir();
        auto loadFromDir = [&](const wchar_t* name) -> HMODULE {
            if (dir.empty()) return nullptr;
            std::wstring full = dir + L"\\" + name;
            HMODULE m = nullptr;
            m = LoadLibraryExW(full.c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!m) m = LoadLibraryW(full.c_str());
            return m;
        };
        // dxil.dll primero cuando existe: dxcompiler.dll lo busca por nombre.
        HMODULE dxil = loadFromDir(L"dxil.dll");
        HMODULE comp = loadFromDir(L"dxcompiler.dll");
        if (!comp) comp = LoadLibraryW(L"dxcompiler.dll");
        if (!comp) {
            g_mods.err = "dxcompiler.dll not found (module dir or default search)";
            g_mods.loaded = false;
            return;
        }
        if (!dxil) dxil = LoadLibraryW(L"dxil.dll");
        FARPROC pc = GetProcAddress(comp, "DxcCreateInstance");
        if (!pc) {
            g_mods.err = "dxcompiler.dll has no DxcCreateInstance";
            g_mods.loaded = false;
            return;
        }
        g_mods.comp = comp;
        g_mods.dxil = dxil;
        g_mods.create_comp = reinterpret_cast<DxcCreateInstanceProc>(pc);
        g_mods.create_dxil = g_mods.create_comp;
        if (dxil) {
            FARPROC pd = GetProcAddress(dxil, "DxcCreateInstance");
            if (pd) g_mods.create_dxil = reinterpret_cast<DxcCreateInstanceProc>(pd);
        }
        g_mods.loaded = true;
    } catch (...) {
        g_mods.err = "exception loading dxcompiler.dll";
        g_mods.loaded = false;
    }
}

const DxcModules* Mods(std::string* err) {
    std::call_once(g_loadOnce, []() { LoadModules(); });
    if (!g_mods.loaded) {
        if (err) *err = g_mods.err.empty() ? "dxcompiler.dll unavailable" : g_mods.err;
        return nullptr;
    }
    return &g_mods;
}

template <class T>
bool CreateInstance(DxcCreateInstanceProc fn, REFCLSID clsid, REFIID iid, Com<T>& out,
                    std::int32_t* out_hr, std::string* err, const char* what) {
    if (!fn) {
        if (out_hr) *out_hr = kHrFail;
        if (err) *err = std::string("DxcCreateInstance unavailable for ") + what;
        return false;
    }
    void* p = nullptr;
    HRESULT hr = fn(clsid, iid, &p);
    if (FAILED(hr) || !p) {
        if (p) static_cast<IUnknown*>(p)->Release();
        if (out_hr) *out_hr = FAILED(hr) ? static_cast<std::int32_t>(hr) : kHrFail;
        if (err) *err = std::string("DxcCreateInstance(") + what + ") failed " + FormatHr(*out_hr);
        return false;
    }
    out.p = static_cast<T*>(p);
    return true;
}

std::string BlobText(IDxcBlob* blob) {
    if (!blob) return {};
    const char* p = static_cast<const char*>(blob->GetBufferPointer());
    size_t n = blob->GetBufferSize();
    if (!p || n == 0) return {};
    while (n > 0 && p[n - 1] == '\0') --n;
    return std::string(p, n);
}

std::vector<uint8_t> BlobBytes(IDxcBlob* blob) {
    std::vector<uint8_t> out;
    if (!blob) return out;
    const uint8_t* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
    size_t n = blob->GetBufferSize();
    if (p && n) out.assign(p, p + n);
    return out;
}

std::string ErrorsOf(IDxcOperationResult* op) {
    if (!op) return {};
    Com<IDxcBlobEncoding> errBlob;
    if (SUCCEEDED(op->GetErrorBuffer(errBlob.put())) && errBlob.get()) return BlobText(errBlob.get());
    return {};
}

std::int32_t CheckOpStatus(IDxcOperationResult* op, std::string* err, const char* what) {
    if (!op) {
        if (err) *err = std::string(what) + ": null operation result";
        return kHrFail;
    }
    HRESULT callHr = S_OK;
    HRESULT st = S_OK;
    callHr = op->GetStatus(&st);
    if (FAILED(callHr)) st = callHr;
    if (SUCCEEDED(st)) return 0;
    std::int32_t hr = static_cast<std::int32_t>(st);
    std::string text = ErrorsOf(op);
    if (err) {
        if (!text.empty())
            *err = text;
        else
            *err = std::string(what) + " failed " + FormatHr(hr);
    }
    return hr;
}

std::int32_t GetResultBlob(IDxcOperationResult* op, Com<IDxcBlob>& out, std::string* err, const char* what) {
    std::int32_t hr = CheckOpStatus(op, err, what);
    if (hr != 0) return hr;
    HRESULT r = op->GetResult(out.put());
    if (FAILED(r) || !out.get()) {
        if (err) *err = std::string(what) + ": no result blob";
        return FAILED(r) ? static_cast<std::int32_t>(r) : kHrFail;
    }
    return 0;
}

#endif  // MESH_HYBRID_WITH_DXC

}  // namespace

std::int32_t Disassemble(const std::vector<uint8_t>& container, std::string* out_ll, std::string* err) {
    if (out_ll) out_ll->clear();
#ifdef MESH_HYBRID_WITH_DXC
    try {
        if (container.empty()) {
            if (err) *err = "disassemble: empty bytecode";
            return static_cast<std::int32_t>(0x80070057L);
        }
        const DxcModules* mods = Mods(err);
        if (!mods) return kHrFail;
        Com<IDxcCompiler3> comp;
        std::int32_t hr = 0;
        if (!CreateInstance(mods->create_comp, CLSID_DxcCompiler, __uuidof(IDxcCompiler3), comp, &hr, err,
                            "compiler3"))
            return hr;
        DxcBuffer buf{};
        buf.Ptr = container.data();
        buf.Size = container.size();
        buf.Encoding = 0;
        Com<IDxcResult> res;
        HRESULT callHr = comp->Disassemble(&buf, __uuidof(IDxcResult), reinterpret_cast<void**>(res.put()));
        if (FAILED(callHr) || !res.get()) {
            if (err) *err = "Disassemble failed " + FormatHr(static_cast<std::int32_t>(callHr));
            return FAILED(callHr) ? static_cast<std::int32_t>(callHr) : kHrFail;
        }
        Com<IDxcBlob> blob;
        hr = GetResultBlob(static_cast<IDxcOperationResult*>(res.get()), blob, err, "disassemble");
        if (hr != 0) return hr;
        if (out_ll) *out_ll = BlobText(blob.get());
        return 0;
    } catch (...) {
        if (err) *err = "exception in Disassemble";
        return kHrFail;
    }
#else
    (void)container;
    if (err) *err = "mesh_dxil built without MESH_HYBRID_WITH_DXC";
    return kHrFail;
#endif
}

std::int32_t Assemble(const std::string& ll, std::vector<uint8_t>* out_blob, std::string* err) {
    if (out_blob) out_blob->clear();
#ifdef MESH_HYBRID_WITH_DXC
    try {
        const DxcModules* mods = Mods(err);
        if (!mods) return kHrFail;
        if (ll.size() > 0xFFFFFFFFull) {
            if (err) *err = "assemble: LLVM text too large";
            return static_cast<std::int32_t>(0x80070057L);
        }
        Com<IDxcLibrary> lib;
        Com<IDxcAssembler> assembler;
        Com<IDxcValidator> validator;
        std::int32_t hr = 0;
        if (!CreateInstance(mods->create_comp, CLSID_DxcLibrary, __uuidof(IDxcLibrary), lib, &hr, err, "library"))
            return hr;
        if (!CreateInstance(mods->create_comp, CLSID_DxcAssembler, __uuidof(IDxcAssembler), assembler, &hr, err,
                            "assembler"))
            return hr;
        if (!CreateInstance(mods->create_dxil, CLSID_DxcValidator, __uuidof(IDxcValidator), validator, &hr, err,
                            "validator"))
            return hr;
        Com<IDxcBlobEncoding> src;
        HRESULT cb = lib->CreateBlobWithEncodingFromPinned(
            ll.data(), static_cast<UINT32>(ll.size()), DXC_CP_UTF8, src.put());
        if (FAILED(cb) || !src.get()) {
            if (err) *err = "CreateBlob failed " + FormatHr(static_cast<std::int32_t>(cb));
            return FAILED(cb) ? static_cast<std::int32_t>(cb) : kHrFail;
        }
        Com<IDxcOperationResult> asmOp;
        HRESULT ah = assembler->AssembleToContainer(src.get(), asmOp.put());
        if (FAILED(ah)) {
            std::string detail = ErrorsOf(asmOp.get());
            if (err) *err = "assembly failed " + FormatHr(static_cast<std::int32_t>(ah)) +
                            (detail.empty() ? "" : ": " + detail);
            return static_cast<std::int32_t>(ah);
        }
        Com<IDxcBlob> container;
        hr = GetResultBlob(asmOp.get(), container, err, "assembly");
        if (hr != 0) return hr;
        Com<IDxcOperationResult> valOp;
        HRESULT vh = validator->Validate(container.get(), DxcValidatorFlags_InPlaceEdit, valOp.put());
        if (FAILED(vh)) {
            std::string detail = ErrorsOf(valOp.get());
            if (err) *err = "validation failed " + FormatHr(static_cast<std::int32_t>(vh)) +
                            (detail.empty() ? "" : ": " + detail);
            return static_cast<std::int32_t>(vh);
        }
        hr = CheckOpStatus(valOp.get(), err, "validation");
        if (hr != 0) {
            if (err && !err->empty() && err->rfind("validation", 0) != 0) *err = "validation failed: " + *err;
            return hr;
        }
        if (out_blob) *out_blob = BlobBytes(container.get());
        return 0;
    } catch (...) {
        if (err) *err = "exception in Assemble";
        return kHrFail;
    }
#else
    (void)ll;
    if (err) *err = "mesh_dxil built without MESH_HYBRID_WITH_DXC";
    return kHrFail;
#endif
}

std::int32_t CompileHlsl(const std::string& hlsl, const std::wstring& target,
                         std::vector<uint8_t>* out_blob, std::string* err) {
    if (out_blob) out_blob->clear();
#ifdef MESH_HYBRID_WITH_DXC
    try {
        const DxcModules* mods = Mods(err);
        if (!mods) return kHrFail;
        if (hlsl.size() > 0xFFFFFFFFull) {
            if (err) *err = "compile: HLSL too large";
            return static_cast<std::int32_t>(0x80070057L);
        }
        Com<IDxcLibrary> lib;
        Com<IDxcCompiler3> comp;
        std::int32_t hr = 0;
        if (!CreateInstance(mods->create_comp, CLSID_DxcLibrary, __uuidof(IDxcLibrary), lib, &hr, err, "library"))
            return hr;
        if (!CreateInstance(mods->create_comp, CLSID_DxcCompiler, __uuidof(IDxcCompiler3), comp, &hr, err,
                            "compiler3"))
            return hr;
        Com<IDxcBlobEncoding> src;
        HRESULT cb = lib->CreateBlobWithEncodingFromPinned(
            hlsl.data(), static_cast<UINT32>(hlsl.size()), DXC_CP_UTF8, src.put());
        if (FAILED(cb) || !src.get()) {
            if (err) *err = "CreateBlob failed " + FormatHr(static_cast<std::int32_t>(cb));
            return FAILED(cb) ? static_cast<std::int32_t>(cb) : kHrFail;
        }
        const wchar_t* targetArg = target.c_str();
        const wchar_t* args[] = {L"-T", targetArg, L"-E", L"main", L"-O3"};
        DxcBuffer buf{};
        buf.Ptr = src->GetBufferPointer();
        buf.Size = src->GetBufferSize();
        buf.Encoding = DXC_CP_UTF8;
        Com<IDxcResult> res;
        HRESULT ch = comp->Compile(&buf, args, static_cast<UINT32>(sizeof(args) / sizeof(args[0])), nullptr,
                                   __uuidof(IDxcResult), reinterpret_cast<void**>(res.put()));
        if (FAILED(ch) || !res.get()) {
            if (err) *err = "compile call failed " + FormatHr(static_cast<std::int32_t>(ch));
            return FAILED(ch) ? static_cast<std::int32_t>(ch) : kHrFail;
        }
        Com<IDxcBlob> blob;
        hr = GetResultBlob(static_cast<IDxcOperationResult*>(res.get()), blob, err, "compile");
        if (hr != 0) return hr;
        if (out_blob) *out_blob = BlobBytes(blob.get());
        return 0;
    } catch (...) {
        if (err) *err = "exception in CompileHlsl";
        return kHrFail;
    }
#else
    (void)hlsl;
    (void)target;
    if (err) *err = "mesh_dxil built without MESH_HYBRID_WITH_DXC";
    return kHrFail;
#endif
}

}  // namespace mh::dxil::dxc
