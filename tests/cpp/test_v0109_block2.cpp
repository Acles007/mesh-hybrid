// Pruebas unitarias Hotfix v0.10.9 (Bloque 2, paridad Rust v0.10.9):
//  - scratch por CL: generacion de owners, seal/drain/release_unsubmitted
//  - aislamiento de rangos FAST/FALLBACK/AS (intra-CL permitido, cross-CL
//    denegado), allocator de intervalos O(N log N) y tope de batch de fusion
//  - ClState: emuScratchState/emuScratchGen en Reset/ClearState/Close/uploadReset
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <utility>
#include <vector>

#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/track.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0109_block2: %s\n", what);
        ++g_failures;
    }
}

using namespace mh::emu;

constexpr uint64_t kScratchTotalBytes = 0x11510100ull;
constexpr uint64_t kTotalStress = kScratchTotalBytes + 31ull * (2ull << 20);

void TestScratchPredicatesAndBatch() {
    Check(kScratchFastSlotStride == (2ull << 20), "scratch: slot stride 2 MiB");
    Check(kScratchFastSlots == 32u, "scratch: 32 slots FAST");
    Check(kScratchFastZoneBytes == (64ull << 20), "scratch: zona FAST 64 MiB");
    Check(kScratchNoSlot == 0xFFFFFFFFu, "scratch: sentinel no-slot");
    Check(kScratchCapBytes == (256ull << 20), "scratch: cap 256 MiB");
    Check(kScratchDrawArgsOffset == (256ull << 20), "scratch: draw-args offset 256 MiB");
    Check(kScratchDrawArgsRegionBytes == (64ull << 10), "scratch: draw-args region 64 KiB");
    Check(kScratchItemMaxRel == (kScratchDrawArgsOffset + kScratchDrawArgsRegionBytes + (1ull << 20)),
          "scratch: item max rel = trash end");
    Check(kEmuScratchRead == (D3D12_RESOURCE_STATE_INDEX_BUFFER |
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                              D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
                              D3D12_RESOURCE_STATE_COPY_SOURCE),
          "scratch: K_SCRATCH_READ bits");

    Check(ScratchOwnerActive(7, 2, 7, 2), "owner: active misma CL+gen");
    Check(!ScratchOwnerActive(7, 2, 7, 3), "owner: gen distinta no activa");
    Check(!ScratchOwnerActive(7, 2, 8, 2), "owner: CL distinta no activa");
    Check(ScratchOwnerShouldSeal(7, 2, 0, 7, 2), "owner: seal si fence 0 y misma gen");
    Check(!ScratchOwnerShouldSeal(7, 2, 5, 7, 2), "owner: no seal si ya sellado");
    Check(!ScratchOwnerShouldSeal(7, 2, 0, 7, 3), "owner: no seal de gen antigua");
    Check(!ScratchOwnerShouldDrain(0, 100), "owner: fence 0 nunca drena");
    Check(!ScratchOwnerShouldDrain(11, 10), "owner: fence futura no drena");
    Check(ScratchOwnerShouldDrain(10, 10), "owner: fence completada drena");
    Check(ScratchOwnerShouldReleaseUnsubmitted(7, 0, 7), "owner: release no enviado misma CL");
    Check(!ScratchOwnerShouldReleaseUnsubmitted(7, 5, 7), "owner: enviado no se libera");
    Check(!ScratchOwnerShouldReleaseUnsubmitted(7, 0, 8), "owner: otra CL no se libera");

    // scratch_batch_cap_matches_ring_slots
    Check(!ScratchBatchFull(0, 32), "batch: 0/32 no lleno");
    Check(!ScratchBatchFull(31, 32), "batch: 31/32 no lleno");
    Check(ScratchBatchFull(32, 32), "batch: 32/32 lleno");
    Check(ScratchBatchFull(300, 32), "batch: 300/32 lleno");
    Check(!ScratchBatchFull(0, 16), "batch: 0/16 no lleno");
    Check(ScratchBatchFull(16, 16), "batch: 16/16 lleno");
    Check(!ScratchBatchFull(0, 0), "batch: 0/0 no lleno");
    Check(ScratchBatchFull(1, 0), "batch: 1/0 lleno (cap minimo 1)");
}

void TestScratchOwnerGenerationIsolatesResetRerecord() {
    struct Owner {
        uint64_t cl = 0;
        uint64_t gen = 0;
        bool asKind = false;
        uint64_t fence = 0;
        uint64_t base = 0;
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
    };
    auto active = [](const Owner& o, uint64_t cl, uint64_t gen, bool asKind, uint64_t base) {
        return ScratchOwnerActive(o.cl, o.gen, cl, gen) && o.asKind == asKind && o.base == base;
    };
    auto seal = [](std::vector<Owner>& owners, uint64_t cl, uint64_t gen, uint64_t fence) {
        for (Owner& o : owners) {
            if (ScratchOwnerShouldSeal(o.cl, o.gen, o.fence, cl, gen)) o.fence = fence;
        }
    };
    auto drain = [](std::vector<Owner>& owners, uint64_t completed) {
        std::vector<Owner> keep;
        keep.reserve(owners.size());
        for (const Owner& o : owners) {
            if (!ScratchOwnerShouldDrain(o.fence, completed)) keep.push_back(o);
        }
        owners.swap(keep);
    };
    auto releaseUnsubmitted = [](std::vector<Owner>& owners, uint64_t cl) {
        std::vector<Owner> keep;
        keep.reserve(owners.size());
        for (const Owner& o : owners) {
            if (!ScratchOwnerShouldReleaseUnsubmitted(o.cl, o.fence, cl)) keep.push_back(o);
        }
        owners.swap(keep);
    };

    constexpr uint64_t kCl1 = 1;
    constexpr uint64_t kCl2 = 2;
    std::vector<Owner> owners;
    owners.push_back(Owner{kCl1, 1, true, 0, 0, {{0, 0x10510100ull}}});
    owners.push_back(Owner{kCl1, 1, false, 0, 0x6000000ull, {{0x6000000ull, 0x6001000ull}}});
    owners.push_back(Owner{kCl2, 1, false, 0, 0x10400000ull, {{0x10400000ull, 0x10401000ull}}});
    seal(owners, kCl1, 1, 10);
    seal(owners, kCl2, 1, 50);
    Check(owners[0].fence == 10 && owners[1].fence == 10, "gen: seal CL1 gen1 fence 10");
    Check(owners[2].fence == 50, "gen: seal CL2 fence 50");

    // Reset CL1 antes de completar fence 10: los owners enviados NO se liberan.
    releaseUnsubmitted(owners, kCl1);
    Check(owners.size() == 3, "gen: owners enviados no se liberan como unsubmitted");
    const uint64_t gen2 = 2;
    Check(!active(owners[0], kCl1, gen2, true, 0), "gen: owner AS gen1 no activo en gen2");
    Check(!active(owners[1], kCl1, gen2, false, 0x6000000ull),
          "gen: owner FAST gen1 no activo en gen2");

    // Nueva grabacion gen2 no reutiliza owners antiguos; sella con fence 20.
    owners.push_back(Owner{kCl1, gen2, true, 0, 0, {{0, 0x10510100ull}}});
    owners.push_back(Owner{kCl1, gen2, false, 0, 0x6002000ull, {{0x6002000ull, 0x6003000ull}}});
    seal(owners, kCl1, gen2, 20);
    Check(owners[0].fence == 10 && owners[1].fence == 10, "gen: fence antiguo intacto");
    Check(owners[3].fence == 20 && owners[4].fence == 20, "gen: nueva gen sella fence 20");
    Check(owners[2].fence == 50, "gen: CL2 intacta");

    // Completar fence 10 drena solo owners antiguos de CL1/gen1.
    drain(owners, 10);
    Check(owners.size() == 3, "gen: drain 10 deja gen2 + CL2");
    bool hasOld = false, hasGen2 = false, hasCl2 = false;
    for (const Owner& o : owners) {
        if (o.cl == kCl1 && o.gen == 1) hasOld = true;
        if (o.cl == kCl1 && o.gen == gen2) hasGen2 = true;
        if (o.cl == kCl2 && o.fence == 50) hasCl2 = true;
    }
    Check(!hasOld && hasGen2 && hasCl2, "gen: drain 10 conserva gen2 y CL2");
    drain(owners, 20);
    Check(owners.size() == 1 && owners[0].cl == kCl2, "gen: drain 20 libera gen2, deja CL2");
    drain(owners, 50);
    Check(owners.empty(), "gen: drain 50 libera CL2");

    // Grabacion abandonada (fence 0) se libera en reset; owner nuevo fence 0
    // sobrevive drain hasta sellarse.
    std::vector<Owner> abandoned;
    abandoned.push_back(Owner{kCl1, 3, true, 0, 0, {{0, 0x10510100ull}}});
    abandoned.push_back(Owner{kCl1, 4, false, 0, 0x6000000ull, {{0x6000000ull, 0x6001000ull}}});
    releaseUnsubmitted(abandoned, kCl1);
    Check(abandoned.empty(), "gen: release unsubmitted drena fence 0");
    abandoned.push_back(Owner{kCl1, 5, true, 0, 0, {{0, 0x10510100ull}}});
    drain(abandoned, 100);
    Check(abandoned.size() == 1, "gen: fence 0 sobrevive drain");
    seal(abandoned, kCl1, 5, 30);
    Check(abandoned[0].fence == 30, "gen: seal gen5 fence 30");
    drain(abandoned, 29);
    Check(abandoned.size() == 1, "gen: drain 29 no libera fence 30");
    drain(abandoned, 30);
    Check(abandoned.empty(), "gen: drain 30 libera fence 30");
}

void TestScratchRangesAndIntraCrossCl() {
    // make_scratch_alloc / scratch_item_ranges.
    ScratchSlotAlloc a{};
    const uint64_t base = kScratchFastSlotStride;  // slot 1 = 2 MiB
    Check(MakeScratchAlloc(1, base, kTotalStress, 0x1000, 0x100000, 0, true, a),
          "range: fast alloc valida");
    Check(a.slot == 1 && a.baseOffset == base && a.idxLo == base && a.idxHi == base + 0x1000,
          "range: fast idx [base, base+usedIdx)");
    Check(a.vtxLo == 0 && a.vtxHi == 0, "range: fast sin vtx");
    Check(a.extraLo == base + kScratchDrawArgsOffset && a.extraHi == a.extraLo + 0x1000,
          "range: fast extra draw-args");
    ScratchByteRange ranges[3];
    ScratchItemRanges(base, 0x1000, 0x100000, 0, true, ranges);
    Check(ranges[0].lo == a.idxLo && ranges[0].hi == a.idxHi && ranges[1].lo == 0 && ranges[1].hi == 0 &&
              ranges[2].lo == a.extraLo && ranges[2].hi == a.extraHi,
          "range: ScratchItemRanges coincide con MakeScratchAlloc");

    ScratchSlotAlloc bad{};
    Check(!MakeScratchAlloc(0, base + 128, kTotalStress, 0x1000, 0, 0, true, bad),
          "range: base no 256-aligned rechazada");
    Check(!MakeScratchAlloc(0, base, kTotalStress, 0, 0, 0, true, bad),
          "range: usedIdx 0 rechazado");
    Check(!MakeScratchAlloc(0, base, kTotalStress, kScratchCapBytes + 256, 0, 0, true, bad),
          "range: fast idx > cap rechazado");
    Check(!MakeScratchAlloc(0, kTotalStress, kTotalStress, 256, 0, 0, false, bad),
          "range: base + itemMaxRel > total rechazado");

    // FALLBACK con rango de vertices real.
    ScratchSlotAlloc fb{};
    const uint64_t fbBase = kScratchFastZoneBytes;  // 64 MiB
    Check(MakeScratchAlloc(0, fbBase, kTotalStress, 0x2000, 0x4000, 0x3000, false, fb),
          "range: fallback alloc valida");
    Check(fb.vtxLo == fbBase + 0x4000 && fb.vtxHi == fbBase + 0x7000,
          "range: fallback vtx = base+idxRegion..+usedVtx");
    Check(!MakeScratchAlloc(0, fbBase, kTotalStress, 0x2000, kScratchCapBytes, 0x1000, false, bad),
          "range: fallback vtx fuera de cap rechazado");
    ScratchItemRanges(fbBase, 0x2000, 0x4000, 0x3000, false, ranges);
    Check(ranges[1].lo == fb.vtxLo && ranges[1].hi == fb.vtxHi, "range: vtx ranges exactos");
    ScratchByteRange extraCap[3];
    ScratchItemRanges(fbBase, 0x20000, 0x4000, 0x3000, false, extraCap);
    Check(extraCap[2].hi - extraCap[2].lo == kScratchDrawArgsRegionBytes,
          "range: extra draw-args limitado a 64 KiB");

    // Overlap helpers.
    Check(ScratchRangesOverlap(10, 20, 20, 30) == false, "overlap: adyacentes no solapan");
    Check(ScratchRangesOverlap(10, 21, 20, 30), "overlap: intervalo solapado");
    ScratchSlotAlloc x{};
    ScratchSlotAlloc y{};
    Check(TryAllocScratchAtBase(nullptr, 0, nullptr, 0, 0, fbBase, kTotalStress, 0x2000, 0x4000, 0x3000,
                                false, x),
          "overlap: alloc base x");
    Check(TryAllocScratchAtBase(nullptr, 0, nullptr, 0, 1, fbBase + 0x1000, kTotalStress, 0x2000, 0x4000,
                                0x3000, false, y),
          "overlap: segunda base distinta x");
    ScratchSlotAlloc clash{};
    Check(!TryAllocScratchAtBase(&x, 1, nullptr, 0, 1, fbBase + 0x1000, kTotalStress, 0x2000, 0x4000,
                                 0x3000, false, clash),
          "overlap: own pending solapado rechazado");
    ScratchSlotAlloc foreign[1] = {x};
    Check(!TryAllocScratchAtBase(nullptr, 0, foreign, 1, 1, fbBase + 0x1000, kTotalStress, 0x2000, 0x4000,
                                 0x3000, false, clash),
          "overlap: foreign solapado rechazado");
    // Mismo base/overlap total entre allocs y slots distintos sin solape.
    ScratchSlotAlloc sameA{};
    ScratchSlotAlloc sameB{};
    Check(MakeScratchAlloc(0, base, kTotalStress, 0x1000, 0x100000, 0, true, sameA) &&
              MakeScratchAlloc(1, base, kTotalStress, 0x1000, 0x100000, 0, true, sameB),
          "overlap: dos allocs en misma base");
    Check(ScratchAllocsOverlap(sameA, sameB), "overlap: misma base/index solapa");
    Check(!ScratchAllocsOverlap(a, sameA) == false, "overlap: misma base fast solapa");
    ScratchSlotAlloc diffBase{};
    Check(MakeScratchAlloc(2, base + kScratchFastSlotStride, kTotalStress, 0x1000, 0x100000, 0, true,
                           diffBase),
          "overlap: alloc slot siguiente");
    Check(!ScratchAllocsOverlap(a, diffBase), "overlap: slots FAST distintos no solapan");

    // Intra-CL permitido (mismo cl) / cross-CL denegado (distinto cl).
    ScratchByteRange fastRange[3];
    ScratchItemRanges(kScratchFastZoneBytes + kScratchFastSlotStride, 0x2000, 0, 0, true, fastRange);
    ScratchByteRange fallbackRange[3];
    ScratchItemRanges(kScratchFastZoneBytes + 0x100000, 0x2000, 0x4000, 0x3000, false, fallbackRange);
    ScratchByteRange asRange[1] = {{0, kScratchTotalBytes}};
    Check(!ScratchRangesConflictOtherCl(1, fastRange, 3, 1, fallbackRange, 3),
          "owner: misma CL permite solape/reuso ordenado");
    Check(!ScratchRangesConflictOtherCl(1, asRange, 1, 1, fastRange, 3),
          "owner: misma CL permite AS + no-AS");
    Check(ScratchRangesConflictOtherCl(1, fastRange, 3, 2, fastRange, 3),
          "owner: CL distinta con mismo rango FAST denegada");
    Check(ScratchRangesConflictOtherCl(1, asRange, 1, 2, fallbackRange, 3),
          "owner: AS de otra CL solapa cualquier no-AS (exclusivo)");
    Check(!ScratchRangesConflictOtherCl(1, fastRange, 3, 2, fallbackRange, 3),
          "owner: CL distintas con rangos FAST/FALLBACK disjuntos permitidas");

    // Windowed FAST tight packing (+2048/2048 -> 2 MiB exactos, siguiente rechazado).
    {
        std::vector<ScratchSlotAlloc> allocs;
        const uint64_t winBase = 3ull * kScratchFastSlotStride;
        bool allOk = true;
        for (uint32_t i = 0; i < 1024u; ++i) {
            ScratchSlotAlloc w{};
            if (!TryAllocScratchWindowed(allocs.data(), allocs.size(), nullptr, 0, 3u, winBase,
                                         kScratchFastSlotStride, kScratchFastSlotStride, kTotalStress,
                                         2048ull, 0ull, 0ull, true, w)) {
                allOk = false;
                break;
            }
            if (w.baseOffset != winBase + static_cast<uint64_t>(i) * 2048ull) allOk = false;
            allocs.push_back(w);
        }
        Check(allOk && allocs.size() == 1024u, "windowed: 1024 items de 2 KiB llenan 2 MiB exacto");
        ScratchSlotAlloc more{};
        Check(!TryAllocScratchWindowed(allocs.data(), allocs.size(), nullptr, 0, 3u, winBase,
                                       kScratchFastSlotStride, kScratchFastSlotStride, kTotalStress,
                                       2048ull, 0ull, 0ull, true, more),
              "windowed: item 1025 rechazado (ventana llena)");
        ScratchSlotAlloc foreignOverlap{};
        Check(MakeScratchAlloc(3, winBase, kTotalStress, 2048ull, 0, 0, true, foreignOverlap),
              "windowed: foreign alloc base");
        ScratchSlotAlloc wf{};
        Check(!TryAllocScratchWindowed(nullptr, 0, &foreignOverlap, 1, 3u, winBase, kScratchFastSlotStride,
                                       kScratchFastSlotStride, kTotalStress, 2048ull, 0ull, 0ull, true, wf),
              "windowed: solape con foreign rechazado");
    }
    // Windowed FALLBACK stride packing por slot.
    {
        std::vector<ScratchSlotAlloc> allocs;
        const uint64_t winBase = kScratchFastZoneBytes;
        const uint64_t winSize = 1ull << 20;
        const uint64_t stride = 4096ull;
        for (int i = 0; i < 4; ++i) {
            ScratchSlotAlloc w{};
            Check(TryAllocScratchWindowed(allocs.data(), allocs.size(), nullptr, 0, 0u, winBase, winSize,
                                          stride, kTotalStress, 2048ull, 2048ull, 0ull, false, w),
                  "windowed-fb: alloc ok");
            Check(w.baseOffset == winBase + static_cast<uint64_t>(i) * stride,
                  "windowed-fb: base = winBase + slot*stride");
            allocs.push_back(w);
        }
    }
}

void TestFindFreeScratchBaseIntervalsAlignmentAndExhaustion() {
    const uint64_t total = kTotalStress;
    const uint64_t maxBase = total - kScratchItemMaxRel;
    const uint64_t start = kScratchFastZoneBytes;
    uint64_t b = 0;

    // Obstaculo [0,1024) con idx len 256: por debajo de start no afecta.
    ScratchByteRange obs0[1] = {{0, 1024}};
    Check(FindFreeScratchBase(obs0, 1, nullptr, 0, start, maxBase, total, 256, 8192, 0, false, b) &&
              (b % 256 == 0) && b == start,
          "findbase: obstaculo bajo start no afecta (start alineado)");

    // Obstaculo exactamente en start: [start, start+1024) => base salta 1024.
    ScratchByteRange obs1[1] = {{start, start + 1024}};
    Check(FindFreeScratchBase(obs1, 1, nullptr, 0, start, maxBase, total, 256, 8192, 0, false, b) &&
              b == start + 1024,
          "findbase: obstaculo en start => start+1024");

    // Colisiones exactas de base: start y start+256 prohibidas => start+512.
    const uint64_t forbidden[2] = {start, start + 256};
    Check(FindFreeScratchBase(nullptr, 0, forbidden, 2, start, maxBase, total, 256, 8192, 0, false, b) &&
              b == start + 512,
          "findbase: forbidden exact bases saltan a start+512");

    // Agotamiento.
    ScratchByteRange obsAll[1] = {{0, total}};
    Check(!FindFreeScratchBase(obsAll, 1, nullptr, 0, start, maxBase, total, 256, 8192, 0, false, b),
          "findbase: obstaculo cubre todo -> agotado");
    Check(!FindFreeScratchBase(nullptr, 0, nullptr, 0, start, maxBase, total, 0, 8192, 0, false, b),
          "findbase: usedIdx 0 -> sin base");

    // Alineacion: start no alineado se redondea a 256.
    uint64_t bUnaligned = 0;
    Check(FindFreeScratchBase(nullptr, 0, nullptr, 0, start + 1, maxBase, total, 256, 0, 0, false,
                              bUnaligned) &&
              bUnaligned == start + 256 && (bUnaligned % 256 == 0),
          "findbase: start no alineado redondea a 256");

    // Solape con rango de vertices: el obstaculo relativo a idx_region tambien
    // desplaza la base candidata.
    ScratchByteRange obsVtx[1] = {{start + 8192, start + 8192 + 512}};
    uint64_t bVtx = 0;
    Check(FindFreeScratchBase(obsVtx, 1, nullptr, 0, start, maxBase, total, 256, 8192, 512, false, bVtx) &&
              bVtx == start + 512,
          "findbase: obstaculo de vtx prohibe base start y avanza 512");
}

void TestFindFreeScratchBaseFallbackStress() {
    const uint64_t total = kTotalStress;
    const uint64_t maxBase = total - kScratchItemMaxRel;
    const uint64_t start = kScratchFastZoneBytes;
    {
        const uint64_t idxRegion = 143ull << 20;
        const uint64_t usedIdx = 4096ull;
        const uint64_t usedVtx = 4096ull;
        std::vector<ScratchByteRange> obstacles;
        std::vector<uint64_t> bases;
        obstacles.reserve(900);
        bases.reserve(300);
        const auto t0 = std::chrono::steady_clock::now();
        for (int iter = 0; iter < 300; ++iter) {
            uint64_t base = 0;
            if (!FindFreeScratchBase(obstacles.data(), obstacles.size(), nullptr, 0, start, maxBase, total,
                                     usedIdx, idxRegion, usedVtx, false, base)) {
                Check(false, "fallback300: find_free_scratch_base sin base");
                return;
            }
            Check((base % 256) == 0, "fallback300: base 256-aligned");
            ScratchSlotAlloc alloc{};
            if (!MakeScratchAlloc(0, base, total, usedIdx, idxRegion, usedVtx, false, alloc)) {
                Check(false, "fallback300: MakeScratchAlloc fallo");
                return;
            }
            for (const ScratchByteRange& ob : obstacles) {
                const bool ov = ScratchRangesOverlap(alloc.idxLo, alloc.idxHi, ob.lo, ob.hi) ||
                                ScratchRangesOverlap(alloc.vtxLo, alloc.vtxHi, ob.lo, ob.hi) ||
                                ScratchRangesOverlap(alloc.extraLo, alloc.extraHi, ob.lo, ob.hi);
                if (ov) {
                    Check(false, "fallback300: solape con obstaculo previo");
                    return;
                }
            }
            bases.push_back(base);
            obstacles.push_back(ScratchByteRange{alloc.idxLo, alloc.idxHi});
            obstacles.push_back(ScratchByteRange{alloc.vtxLo, alloc.vtxHi});
            obstacles.push_back(ScratchByteRange{alloc.extraLo, alloc.extraHi});
        }
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
        Check(elapsed.count() < 1000, "fallback300: 300 allocations < 1 s");
        std::vector<uint64_t> sorted = bases;
        std::sort(sorted.begin(), sorted.end());
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
        Check(sorted.size() == 300u, "fallback300: 300 bases unicas");
    }
    {
        const uint64_t idxRegion = 143ull << 20;
        const uint64_t usedIdx = 103680ull;
        const uint64_t usedVtx = 103680ull;
        std::vector<ScratchByteRange> obstacles;
        obstacles.reserve(450);
        uint64_t lastBase = 0;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 150; ++i) {
            uint64_t base = 0;
            if (!FindFreeScratchBase(obstacles.data(), obstacles.size(), nullptr, 0, start, maxBase, total,
                                     usedIdx, idxRegion, usedVtx, false, base)) {
                Check(false, "fallback150: find_free_scratch_base sin base");
                return;
            }
            if (i > 0 && base <= lastBase) {
                Check(false, "fallback150: bases deben avanzar");
            }
            lastBase = base;
            ScratchSlotAlloc alloc{};
            if (!MakeScratchAlloc(0, base, total, usedIdx, idxRegion, usedVtx, false, alloc)) {
                Check(false, "fallback150: MakeScratchAlloc fallo");
                return;
            }
            obstacles.push_back(ScratchByteRange{alloc.idxLo, alloc.idxHi});
            obstacles.push_back(ScratchByteRange{alloc.vtxLo, alloc.vtxHi});
            obstacles.push_back(ScratchByteRange{alloc.extraLo, alloc.extraHi});
        }
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
        Check(elapsed.count() < 1000, "fallback150: 150 allocations stride 103680 < 1 s");
    }
}

void TestClStateScratchResetAndGeneration() {
    void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0x7A109B201ull));
    mh::track::OnCmdDestroyed(cl);
    auto s = mh::track::GetClState(cl);
    Check(s != nullptr, "clstate: estado creado");
    if (!s) return;
    Check(s->emuScratchGen == 1ull, "clstate: emuScratchGen inicial 1");
    Check(s->emuScratchState == mh::emu::kEmuScratchRead, "clstate: scratch state inicial READ");
    Check(s->emuScratchFastSlot == mh::emu::kScratchNoSlot, "clstate: fast slot inicial no-slot");
    Check(s->emuScratchFallbackBases.empty() && !s->emuScratchAsOwned,
          "clstate: fallback/as vacios inicial");

    // OnCmdReset: fullReset + bump generacion; estado scratch vuelve a READ.
    mh::track::OnCmdReset(cl, nullptr);
    s = mh::track::GetClState(cl);
    const uint64_t g0 = s->emuScratchGen;
    Check(g0 != 1ull, "clstate: OnCmdReset incrementa generacion");
    Check(s->emuScratchState == mh::emu::kEmuScratchRead, "clstate: OnCmdReset deja scratch READ");

    // Marcadores de grabacion.
    s->emuScratchFastSlot = 7u;
    s->emuScratchFallbackBases = {0x4000000ull, 0x4002000ull};
    s->emuScratchAsOwned = true;
    s->emuScratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    s->emuUploadSlots.push_back(mh::emu::UploadSlotRef{3u, 42ull});
    s->compute_state_dirty = true;
    s->graphics_state_dirty = true;
    mh::track::SetEmuActive(*s, true);
    s->emuBoundGfxArgs.resize(2);
    s->emuBoundCmpArgs.resize(1);
    {
        const auto f = mh::track::ClStageEmuFlags(cl);
        Check(f.graphics && f.compute, "clstate: ClStageEmuFlags refleja ambos dirty");
    }

    // ClearState: fullReset, NO incrementa generacion ni limpia listas de
    // grabacion (los comandos grabados siguen vigentes para upload/scratch).
    mh::track::OnCmdClearState(cl, nullptr);
    s = mh::track::GetClState(cl);
    Check(s->emuScratchGen == g0, "clstate: ClearState no incrementa generacion");
    Check(s->emuScratchState == mh::emu::kEmuScratchRead, "clstate: ClearState deja scratch READ");
    Check(s->emuScratchFastSlot == 7u && s->emuScratchFallbackBases.size() == 2u &&
              s->emuScratchAsOwned && s->emuUploadSlots.size() == 1u,
          "clstate: ClearState conserva fast/fallback/as/upload slots");
    Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
          "clstate: ClearState limpia flags dirty y emuActive");
    Check(s->emuBoundGfxArgs.empty() && s->emuBoundCmpArgs.empty() && !s->emuVariantCacheValid,
          "clstate: ClearState limpia caches delta/variante");
    {
        const auto f = mh::track::ClStageEmuFlags(cl);
        Check(!f.graphics && !f.compute, "clstate: ClStageEmuFlags limpios tras ClearState");
    }

    // Close: fullReset, NO incrementa generacion ni limpia slots (misma
    // submission); estado scratch vuelve a READ.
    s->emuScratchState = D3D12_RESOURCE_STATE_COPY_DEST;
    s->emuScratchFastSlot = 9u;
    mh::track::OnCmdClose(cl);
    s = mh::track::GetClState(cl);
    Check(s->emuScratchGen == g0, "clstate: Close no incrementa generacion");
    Check(s->emuScratchState == mh::emu::kEmuScratchRead, "clstate: Close deja scratch READ");
    Check(s->emuScratchFastSlot == 9u && s->emuScratchFallbackBases.size() == 2u &&
              s->emuScratchAsOwned && s->emuUploadSlots.size() == 1u,
          "clstate: Close conserva slots de upload/scratch");

    // Reset: incrementa generacion (nueva grabacion aislada).
    mh::track::OnCmdReset(cl, nullptr);
    s = mh::track::GetClState(cl);
    Check(s->emuScratchGen > g0, "clstate: Reset incrementa generacion");
    Check(s->emuScratchState == mh::emu::kEmuScratchRead, "clstate: Reset deja scratch READ");
    const uint64_t g1 = s->emuScratchGen;

    // emuUploadReset (cleanup de CL no enviada): limpia listas y bumpea gen.
    s->emuDevice = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
    s->emuScratchFastSlot = 5u;
    s->emuScratchFallbackBases = {0x5000000ull};
    s->emuScratchAsOwned = true;
    s->emuScratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    s->emuUploadSlots.push_back(mh::emu::UploadSlotRef{1u, 7ull});
    s->emuUploadReset();
    Check(s->emuScratchGen > g1, "clstate: emuUploadReset incrementa generacion");
    Check(s->emuScratchState == mh::emu::kEmuScratchRead,
          "clstate: emuUploadReset deja scratch READ");
    Check(s->emuScratchFastSlot == mh::emu::kScratchNoSlot && s->emuScratchFallbackBases.empty() &&
              !s->emuScratchAsOwned && s->emuUploadSlots.empty() && s->emuDevice == nullptr,
          "clstate: emuUploadReset limpia slots scratch/upload/device");
    Check(!s->emuActive && !mh::track::AnyEmuActive(), "clstate: emuUploadReset sin fuga emuActive");

    // Reset consecutivo sigue incrementando.
    const uint64_t g2 = s->emuScratchGen;
    mh::track::OnCmdReset(cl, nullptr);
    s = mh::track::GetClState(cl);
    Check(s->emuScratchGen != g2, "clstate: resets consecutivos incrementan generacion");
    mh::track::OnCmdDestroyed(cl);
    Check(!mh::track::AnyEmuActive(), "clstate: sin fuga AnyEmuActive tras destroy");
}

}  // namespace

int test_v0109_block2_main() {
    g_failures = 0;
    TestScratchPredicatesAndBatch();
    TestScratchOwnerGenerationIsolatesResetRerecord();
    TestScratchRangesAndIntraCrossCl();
    TestFindFreeScratchBaseIntervalsAlignmentAndExhaustion();
    TestFindFreeScratchBaseFallbackStress();
    TestClStateScratchResetAndGeneration();
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_v0109_block2\n", g_failures);
        return 1;
    }
    std::printf("test_v0109_block2: OK\n");
    return 0;
}
