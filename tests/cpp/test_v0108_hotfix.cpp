// Pruebas unitarias Hotfix v0.10.8 (paridad Rust v0.10.8):
//  - Upload ring multi-bloque (helpers puros de logic.rs)
//  - Reanudacion de chunks sin duplicados (fusion -> inmediata)
//  - Cache negativa de fallos PSO (E_INVALIDARG) + dedupe de detalle
//  - Writer persistente de capture.jsonl (WriteCaptureLine)
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/log.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0108_hotfix: %s\n", what);
        ++g_failures;
    }
}

using namespace mh::emu;

void TestUploadSlotBlockLocal() {
    const UploadBlockIndex a = UploadSlotBlockLocal(0u, 4096u);
    Check(a.block == 0u && a.local == 0u, "ring: slot 0 -> (0,0)");
    const UploadBlockIndex b = UploadSlotBlockLocal(4095u, 4096u);
    Check(b.block == 0u && b.local == 4095u, "ring: slot 4095 -> (0,4095)");
    const UploadBlockIndex c = UploadSlotBlockLocal(4096u, 4096u);
    Check(c.block == 1u && c.local == 0u, "ring: slot 4096 -> (1,0)");
    const UploadBlockIndex d = UploadSlotBlockLocal(8191u, 4096u);
    Check(d.block == 1u && d.local == 4095u, "ring: slot 8191 -> (1,4095)");
    const UploadBlockIndex e = UploadSlotBlockLocal(8192u, 4096u);
    Check(e.block == 2u && e.local == 0u, "ring: slot 8192 -> (2,0)");
    const UploadBlockIndex z = UploadSlotBlockLocal(123u, 0u);
    Check(z.block == 0u && z.local == 0u, "ring: slotsPerBlock 0 -> (0,0)");
    Check(kUploadSlotsPerBlock == 4096u && kUploadMaxBlocks == 32u && kUploadMaxSlots == 131072u,
          "ring: constantes 4096/32/131072");
}

void TestUploadRingReserveRecycle() {
    // Anillo de 2 bloques (8 slots) para probar wrap y reciclaje por fence.
    std::vector<uint64_t> pending(8, 0ull);
    std::vector<uint64_t> owner(8, 0ull);
    uint32_t cursor = 0;
    uint64_t counter = 0;
    std::vector<UploadSlotRef> refs;

    const uint64_t n1 = ReserveUploadRingExisting(pending, owner, cursor, counter, 5ull, 0ull, refs);
    Check(n1 == 5ull && refs.size() == 5u, "ring: reserva 5 slots");
    bool unique = true;
    for (size_t i = 0; i < refs.size(); ++i) {
        Check(pending[refs[i].slot] == kUploadSlotReserved && owner[refs[i].slot] == refs[i].reservaId,
              "ring: slot reservado marca UINT64_MAX y owner");
        for (size_t j = i + 1; j < refs.size(); ++j) {
            if (refs[i].slot == refs[j].slot) unique = false;
        }
    }
    Check(unique, "ring: slots unicos");
    Check(cursor == 5u, "ring: cursor avanza");

    // Sin ejecucion (pending UINT64_MAX) no se puede reciclar ninguno.
    const uint64_t n2 = ReserveUploadRingExisting(pending, owner, cursor, counter, 3ull, 1000ull, refs);
    Check(n2 == 3ull, "ring: reserva los 3 libres restantes");
    Check(refs.size() == 8u, "ring: 8 refs totales");
    std::vector<UploadSlotRef> extra;
    Check(ReserveUploadRingExisting(pending, owner, cursor, counter, 1ull, 1000ull, extra) == 0ull,
          "ring: lleno sin fences completadas no reserva");

    // Asignar ejecucion a las 8 reservas con fence 5 y reciclar con completed=5.
    uint64_t sv = 5;
    bool assigned = true;
    for (const auto& r : refs) {
        if (!AssignUploadSlotExecution(r.slot, r.reservaId, sv, pending, owner)) assigned = false;
    }
    Check(assigned, "ring: assign execution");
    Check(ReserveUploadRingExisting(pending, owner, cursor, counter, 1ull, 4ull, extra) == 0ull,
          "ring: fence 5 no libre con completed 4");
    const uint64_t n3 = ReserveUploadRingExisting(pending, owner, cursor, counter, 4ull, 5ull, extra);
    Check(n3 == 4ull && extra.size() == 4u, "ring: recicla 4 slots con completed=5");
    for (const auto& r : extra) {
        Check(r.reservaId > refs.back().reservaId, "ring: reservaId monotono");
    }

    // Reserva no ejecutada se libera con release_reserved_upload_slot; tras
    // liberar vuelve a ser reservable.
    std::vector<uint64_t> p2(4, 0ull);
    std::vector<uint64_t> o2(4, 0ull);
    uint32_t c2 = 0;
    uint64_t cnt2 = 0;
    std::vector<UploadSlotRef> r2;
    Check(ReserveUploadRingExisting(p2, o2, c2, cnt2, 1ull, 0ull, r2) == 1ull, "ring: reserva p2");
    const UploadSlotRef held = r2.front();
    Check(!ReleaseReservedUploadSlot(held.slot, held.reservaId + 1u, p2, o2),
          "ring: release token distinto rechazado");
    Check(ReleaseReservedUploadSlot(held.slot, held.reservaId, p2, o2), "ring: release token exacto");
    Check(p2[held.slot] == 0ull && o2[held.slot] == 0ull, "ring: slot libre tras release");
    std::vector<UploadSlotRef> r3;
    Check(ReserveUploadRingExisting(p2, o2, c2, cnt2, 1ull, 0ull, r3) == 1ull,
          "ring: slot liberado se puede reservar");
}

void TestUploadGrowthPlan() {
    const UploadGrowthPlan p1 = PlanUploadGrowth(0, 4096, 32, 0, 4096);
    Check(p1.newBlocks == 1 && p1.accepted == 4096, "growth: 4096 requiere 1 bloque");
    const UploadGrowthPlan p2 = PlanUploadGrowth(0, 4096, 32, 0, 4097);
    Check(p2.newBlocks == 2 && p2.accepted == 4097, "growth: 4097 requiere 2 bloques");
    const UploadGrowthPlan p3 = PlanUploadGrowth(32, 4096, 32, 0, 4096);
    Check(p3.newBlocks == 0 && p3.accepted == 0, "growth: tope 32 bloques");
    const UploadGrowthPlan p4 = PlanUploadGrowth(31, 4096, 32, 100, 100000);
    Check(p4.newBlocks == 1 && p4.accepted == 100 + 4096, "growth: tope parcial");
    const UploadGrowthPlan p5 = PlanUploadGrowth(0, 4096, 32, 4096, 4096);
    Check(p5.newBlocks == 0 && p5.accepted == 4096, "growth: ya satisfecho");
    const UploadGrowthPlan p6 = PlanUploadGrowth(0, 0, 32, 0, 10);
    Check(p6.newBlocks == 0 && p6.accepted == 0, "growth: slotsPerBlock 0");
}

void TestChunkCoordsResumeNoDuplicates() {
    // Grid con varios chunks en X/Y/Z: x=130,y=5,z=2; cx=128,cy=3,cz=1.
    const uint32_t x = 130, y = 5, z = 2;
    const uint32_t cx = 128, cy = 3, cz = 1;
    const uint32_t gx = (x + cx - 1) / cx;
    const uint32_t gy = (y + cy - 1) / cy;
    const uint32_t gz = (z + cz - 1) / cz;
    const size_t total = static_cast<size_t>(gx) * gy * gz;

    // Mapeo lineal coincide exactamente con el orden de bucles anidados.
    std::vector<ChunkCoord> linear;
    for (uint32_t oz = 0; oz < z; oz += cz) {
        for (uint32_t oy = 0; oy < y; oy += cy) {
            for (uint32_t ox = 0; ox < x; ox += cx) {
                ChunkCoord ref{};
                ref.ox = ox;
                ref.oy = oy;
                ref.oz = oz;
                ref.nx = (std::min)(cx, x - ox);
                ref.ny = (std::min)(cy, y - oy);
                ref.nz = (std::min)(cz, z - oz);
                linear.push_back(ref);
            }
        }
    }
    Check(linear.size() == total, "chunk: total chunks del grid");
    bool allMatch = true;
    for (size_t k = 0; k < total; ++k) {
        ChunkCoord c{};
        if (!ChunkCoordsAt(k, x, y, z, cx, cy, cz, &c) || c.ox != linear[k].ox || c.oy != linear[k].oy ||
            c.oz != linear[k].oz || c.nx != linear[k].nx || c.ny != linear[k].ny || c.nz != linear[k].nz) {
            allMatch = false;
        }
    }
    Check(allMatch, "chunk: ChunkCoordsAt == orden de bucles anidados");
    ChunkCoord bad{};
    Check(!ChunkCoordsAt(total, x, y, z, cx, cy, cz, &bad), "chunk: indice fuera de rango rechazado");

    // Simula flush intermedio: la fusion encola [0,K) y se corta; la inmediata
    // reanuda en K y emite [K,total). Cada chunk se emite exactamente una vez.
    for (size_t K = 0; K <= total; ++K) {
        std::vector<int> emitted(total, 0);
        // Fusion: while chunkIdx < accepted && chunkIdx < total; corta en K.
        size_t chunkIdx = 0;
        while (chunkIdx < K && chunkIdx < total) {
            ++emitted[chunkIdx];
            ++chunkIdx;
        }
        // Inmediata: reanuda desde chunkIdx (K), nunca desde 0.
        while (chunkIdx < total) {
            ++emitted[chunkIdx];
            ++chunkIdx;
        }
        bool exactOnce = true;
        for (size_t i = 0; i < total; ++i) {
            if (emitted[i] != 1) exactOnce = false;
        }
        if (!exactOnce) {
            Check(false, "chunk: flush intermedio => emision unica por chunk sin omisiones");
            break;
        }
    }
}

void TestPsoNegativeCacheHelpers() {
    // Solo E_INVALIDARG es cacheable; transitorios/device-loss no.
    Check(IsCacheablePsoFailureHr(static_cast<int32_t>(0x80070057u)), "negcache: E_INVALIDARG cacheable");
    Check(!IsCacheablePsoFailureHr(static_cast<int32_t>(0x887A0005u)), "negcache: DEVICE_REMOVED no cacheable");
    Check(!IsCacheablePsoFailureHr(static_cast<int32_t>(0x887A0006u)), "negcache: DEVICE_HUNG no cacheable");
    Check(!IsCacheablePsoFailureHr(static_cast<int32_t>(0x8007000Eu)), "negcache: E_OUTOFMEMORY no cacheable");
    Check(!IsCacheablePsoFailureHr(static_cast<int32_t>(0x80004005u)), "negcache: E_FAIL no cacheable");
    Check(!IsCacheablePsoFailureHr(0), "negcache: S_OK no cacheable");

    ID3D12Device* devA = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x1208u));
    ID3D12Device* devB = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x1209u));
    Check(!IsPsoVariantFailed(devA, 0x1234u, 2u, 0xABu), "negcache: inicial no fallida");
    MarkPsoVariantFailed(devA, 0x1234u, 2u, 0xABu);
    Check(IsPsoVariantFailed(devA, 0x1234u, 2u, 0xABu), "negcache: fallo registrado por (layout,stage,aux)");
    Check(!IsPsoVariantFailed(devA, 0x1234u, 0u, 0xABu), "negcache: stage distinto no fallida");
    Check(!IsPsoVariantFailed(devA, 0x1234u, 2u, 0xACu), "negcache: aux distinto no fallida");
    Check(!IsPsoVariantFailed(devA, 0x1235u, 2u, 0xABu), "negcache: layout distinto no fallida");
    Check(!IsPsoVariantFailed(devB, 0x1234u, 2u, 0xABu), "negcache: device distinto no fallida");
    Check(!IsPsoVariantFailed(nullptr, 0x1234u, 2u, 0xABu), "negcache: dev null false");

    Check(ShouldLogPsoFailureDetail(devA, 0x5555u, 2u, 0u), "negcache: detalle primera vez");
    Check(!ShouldLogPsoFailureDetail(devA, 0x5555u, 2u, 0u), "negcache: detalle dedupe");
    Check(ShouldLogPsoFailureDetail(devA, 0x5555u, 3u, 0u), "negcache: stage distinto detalle");
    Check(ShouldLogPsoFailureDetail(devA, 0x5555u, 2u, 0x9u), "negcache: aux distinto detalle");
    Check(ShouldLogPsoFailureDetail(devB, 0x5555u, 2u, 0u), "negcache: device distinto detalle");
}

void TestPersistentCaptureWriter() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir1 = fs::temp_directory_path(ec) / ("mesh_hybrid_capw1_" + std::to_string(stamp));
    const fs::path dir2 = fs::temp_directory_path(ec) / ("mesh_hybrid_capw2_" + std::to_string(stamp));
    if (ec) return;
    fs::remove_all(dir1, ec);
    fs::remove_all(dir2, ec);
    // captura off: WriteCaptureLine (trazas opt-in) debe seguir escribiendo.
    const bool ok = mh::LogInit(dir1.wstring(), false, true, std::wstring(), false);
    Check(ok, "capwriter: LogInit dir1");
    bool wroteAll = true;
    for (int i = 0; i < 64; ++i) {
        if (!mh::WriteCaptureLine("{\"type\":\"unit_line\",\"i\":" + std::to_string(i) + "}\n")) {
            wroteAll = false;
        }
    }
    Check(wroteAll, "capwriter: WriteCaptureLine 64 lineas true");
    auto readAll = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };
    const fs::path cap1 = dir1 / "capture.jsonl";
    {
        const std::string txt = readAll(cap1);
        Check(txt.find("\"type\":\"session_start\"") != std::string::npos, "capwriter: session_start");
        bool all = true;
        for (int i = 0; i < 64; ++i) {
            if (txt.find("\"i\":" + std::to_string(i) + "}") == std::string::npos) all = false;
        }
        Check(all, "capwriter: 64 lineas visibles sin cerrar (flush por linea)");
        Check(!txt.empty() && txt.back() == '\n', "capwriter: termina en newline");
    }
    // Cambio de logDir: reabre el writer persistente en dir2 y conserva dir1.
    const bool ok2 = mh::LogInit(dir2.wstring(), false, true, std::wstring(), true);
    Check(ok2, "capwriter: LogInit dir2");
    Check(mh::WriteCaptureLine("{\"type\":\"unit_line2\"}\n"), "capwriter: escritura dir2");
    Check(readAll(dir1 / "capture.jsonl").find("\"i\":63}") != std::string::npos,
          "capwriter: dir1 intacto tras cambio de dir");
    Check(readAll(dir2 / "capture.jsonl").find("\"type\":\"unit_line2\"") != std::string::npos,
          "capwriter: dir2 contiene nueva linea");
    // Cierre al pasar logDir vacio.
    (void)mh::LogInit(L"", false, false, std::wstring(), false);
    fs::remove_all(dir1, ec);
    fs::remove_all(dir2, ec);
    mh::LogShutdownNoJoin();
}

}  // namespace

int test_v0108_hotfix_main() {
    g_failures = 0;
    TestUploadSlotBlockLocal();
    TestUploadRingReserveRecycle();
    TestUploadGrowthPlan();
    TestChunkCoordsResumeNoDuplicates();
    TestPsoNegativeCacheHelpers();
    TestPersistentCaptureWriter();
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_v0108_hotfix\n", g_failures);
        return 1;
    }
    std::printf("test_v0108_hotfix: OK\n");
    return 0;
}
