// Pruebas Hito 4.1: LogInit sincrono (session_start + dirs) y
// QueuePsoFailure sincrono (JSON de fallo en disco SIN LogShutdown).
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "../../src/proxy/log.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL log_sync: %s\n", what);
        ++g_failures;
    }
}

std::string ReadAll(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::string();
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

int test_log_sync_main() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path(ec) / ("mesh_hybrid_log_test_" + std::to_string(stamp));
    if (!ec) fs::remove_all(dir, ec);
    if (ec) return 1;

    const bool initOk = mh::LogInit(dir.wstring(), false, true, L"Z:\\logs\\mesh_registry.bin");
    Check(initOk, "LogInit devuelve true");
    Check(mh::LogIsEnabled(), "LogIsEnabled tras LogInit");
    const fs::path capture = dir / "capture.jsonl";
    Check(fs::exists(capture, ec), "capture.jsonl existe sincronamente tras LogInit");
    Check(fs::is_directory(dir / "failed", ec), "logs/failed creado por LogInit");
    Check(fs::is_directory(dir / "shaders", ec), "logs/shaders creado por LogInit");
    {
        const std::string cap = ReadAll(capture);
        Check(cap.find("\"type\":\"session_start\"") != std::string::npos, "session_start sincrono en capture.jsonl");
        Check(cap.find("\"deferred\":true") != std::string::npos, "session_start deferred=true");
        Check(cap.find("\"registry_path\":\"Z:\\\\logs\\\\mesh_registry.bin\"") != std::string::npos,
              "session_start registry_path");
    }

    // QueuePsoFailure sincrono: verificar el fichero SIN llamar a LogShutdown.
    {
        mh::PsoFailureContext ctx;
        ctx.layoutHash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        ctx.rootSigHash = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
        ctx.flags = 0x4000;
        ctx.hasFlags = true;
        ctx.reason = "unit_sync_failure";
        ctx.meshGroupId = 4242;
        ctx.hasMeshGroupId = true;
        ctx.contractName = true;
        const std::string msHash = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
        mh::QueuePsoFailure(msHash, std::string(), std::string(), static_cast<int32_t>(0x887A0005u),
                            "CreatePipelineState", &ctx);
        const fs::path failFile = dir / "failed" / "4242_7766554433221100.json";
        Check(fs::exists(failFile, ec), "QueuePsoFailure escribe JSON sincronamente sin LogShutdown");
        const std::string fj = ReadAll(failFile);
        Check(fj.find("\"hresult\":\"0x887a0005\"") != std::string::npos, "fail JSON hresult");
        Check(fj.find("\"hr\":\"0x887a0005\"") != std::string::npos, "fail JSON hr alias");
        Check(fj.find("\"reason\":\"unit_sync_failure\"") != std::string::npos, "fail JSON reason");
        Check(fj.find("\"mesh_group_id\":4242") != std::string::npos, "fail JSON mesh_group_id");
        Check(fj.find("\"source\":\"CreatePipelineState\"") != std::string::npos, "fail JSON source");
        Check(fj.find("\"layout_hash\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"") !=
                  std::string::npos,
              "fail JSON layout_hash");
    }
    {
        // Fallo legacy sin msHash -> unknown_<hr>_<fnv>.json
        mh::QueuePsoFailure(std::string(), std::string(), std::string(), static_cast<int32_t>(0x80070057u),
                            "CreateComputePipelineState", nullptr);
        bool found = false;
        for (const auto& e : fs::directory_iterator(dir / "failed", ec)) {
            const std::string n = e.path().filename().string();
            if (n.rfind("unknown_80070057_", 0) == 0 && n.size() > 5 &&
                n.substr(n.size() - 5) == ".json") {
                found = true;
                const std::string txt = ReadAll(e.path());
                Check(txt.find("\"hresult\":\"0x80070057\"") != std::string::npos, "legacy fail JSON hresult");
            }
        }
        Check(found, "QueuePsoFailure legacy crea unknown_<hr>_<fnv>.json sincrono");
    }

    // Emit + LogFlushBestEffort (sin join) vuelca a capture.jsonl.
    mh::Emit("unit_event", "\"ok\":true", std::string());
    mh::LogFlushBestEffort();
    {
        const std::string cap = ReadAll(capture);
        Check(cap.find("\"type\":\"unit_event\"") != std::string::npos, "LogFlushBestEffort vuelca Emit");
    }
    char lines[32][512];
    const size_t n = mh::SnapshotRecentLines(&lines[0][0], 512, 32);
    Check(n > 0, "ring recentLines contiene eventos");
    bool sawEvent = false;
    for (size_t i = 0; i < n; ++i)
        if (std::string(lines[i]).find("unit_event") != std::string::npos) sawEvent = true;
    Check(sawEvent, "recentLines contiene el ultimo evento");

    mh::LogShutdownNoJoin();
    fs::remove_all(dir, ec);
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_log_sync\n", g_failures);
        return 1;
    }
    std::printf("test_log_sync: OK\n");
    return 0;
}
