// Pruebas unitarias v0.10.10..v0.10.16 runtime/proxy (paridad Rust):
//  - pool scratch compacto 48 MiB (96/128/72 MiB, 749/765/366 slots), bitmap
//    de runs FAST, reuso/crecimiento same-CL, fragmentacion/diagnostico.
//  - v0.10.16: Occupied con owners unsubmitted falla rapido (<3 ms), reuso
//    FALLBACK cross-CL reemplazando footprint, helpers de conflicto ignoran
//    FALLBACK legacy y conservan FAST/AS, base dedicada index-only grande.
//  - pacing MESH_HYBRID_MAX_INFLIGHT e inflight_wait_target; upload ring
//    MinInflightUploadFence/UploadRingHasReserved.
//  - allocadores secuenciales FAST/FALLBACK y batch de fusion 32.
//  - IndirectFastBinding, capture skip_reason + diagnostico scratch.
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/log.h"
#include "../../src/proxy/track.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v01016_runtime: %s\n", what);
        ++g_failures;
    }
}

using namespace mh::emu;
namespace track = mh::track;

void TestPoolAndInflightParsers() {
    Check(DefaultScratchPoolMb(false, 0ull) == 96u, "pool: default sin VRAM = 96");
    Check(DefaultScratchPoolMb(true, 0ull) == 96u, "pool: VRAM 0 = 96");
    Check(DefaultScratchPoolMb(true, 6ull << 30) == 96u, "pool: VRAM 6 GiB = 96");
    Check(DefaultScratchPoolMb(true, (6ull << 30) + 1ull) == 128u, "pool: VRAM > 6 GiB = 128");
    Check(DefaultScratchPoolMb(true, 24ull << 30) == 128u, "pool: VRAM 24 GiB = 128");

    for (const char* raw : {"", "  ", "off", "OFF", "false", "0", "auto", "abc", "-1"}) {
        Check(ScratchPoolMbFromEnv(raw, true, false, 0ull) == 96u, "pool: env no numerico -> 96");
        Check(ScratchPoolMbFromEnv(raw, true, true, 24ull << 30) == 128u,
              "pool: env no numerico -> 128 con VRAM alta");
    }
    Check(ScratchPoolMbFromEnv("96", true, true, 24ull << 30) == 96u, "pool: env 96");
    Check(ScratchPoolMbFromEnv(" 128 ", true, false, 0ull) == 128u, "pool: env 128 con espacios");
    Check(ScratchPoolMbFromEnv("10", true, false, 0ull) == 72u, "pool: env clamp min 72");
    Check(ScratchPoolMbFromEnv("9999", true, false, 0ull) == 512u, "pool: env clamp max 512");
    Check(ScratchPoolMbFromEnv("72", true, false, 0ull) == 72u, "pool: env 72");
    Check(ScratchPoolMbFromEnv(nullptr, false, true, 24ull << 30) == 128u, "pool: env ausente -> VRAM");

    SetScratchPoolMbOverrideForTest(128);
    Check(EffectiveScratchPoolMb(false, 0ull) == 128u, "pool: override 128");
    SetScratchPoolMbOverrideForTest(10);
    Check(EffectiveScratchPoolMb(false, 0ull) == 72u, "pool: override clamp 72");
    SetScratchPoolMbOverrideForTest(999);
    Check(EffectiveScratchPoolMb(false, 0ull) == 512u, "pool: override clamp 512");
    SetScratchPoolMbOverrideForTest(-1);
    const char* env = std::getenv("MESH_HYBRID_SCRATCH_MB");
    Check(EffectiveScratchPoolMb(false, 0ull) ==
              ScratchPoolMbFromEnv(env, env != nullptr, false, 0ull),
          "pool: override clear vuelve a env/default");

    const uint64_t total96 = ScratchPoolTotalBytes(96);
    const uint64_t total128 = ScratchPoolTotalBytes(128);
    const uint64_t total72 = ScratchPoolTotalBytes(72);
    Check(total96 == (96ull << 20) && total128 == (128ull << 20) && total72 == (72ull << 20),
          "pool: total bytes 96/128/72 MiB");
    Check(kScratchFastSlotStride == 65'792ull && kScratchFastSlots == 765u &&
              kScratchFastBitmapWords == 12u,
          "pool: stride/slots/bitmap words");
    Check(ScratchPoolFastSlotCount(total96) == 749u, "pool: 96 MiB -> 749 slots");
    Check(ScratchPoolFastSlotCount(total128) == 765u, "pool: 128 MiB -> 765 slots");
    Check(ScratchPoolFastSlotCount(total72) == 366u, "pool: 72 MiB -> 366 slots");
    Check(ScratchPoolBaseMax(total128) > 0ull && ScratchPoolBaseMax(total96) == total96 - kScratchItemMaxRel,
          "pool: base max");
    auto checkSlotsFit = [](uint64_t total, uint32_t count) {
        const uint64_t lastBase = static_cast<uint64_t>(count - 1u) * kScratchFastSlotStride;
        return lastBase + kScratchFastSlotStride <= kScratchCapBytes &&
               lastBase + kScratchItemMaxRel <= total;
    };
    Check(checkSlotsFit(total96, 749u) && checkSlotsFit(total128, 765u) && checkSlotsFit(total72, 366u),
          "pool: ultimo slot dentro de arena y pool");
    Check(kScratchFastZoneBytes == kScratchFastSlotStride * 765ull &&
              kScratchFastZoneBytes <= kScratchCapBytes,
          "pool: zona FAST 765 slots <= 48 MiB");
    Check(kScratchEmuVsParamsOffset + kScratchEmuVsParamsBytes <= kScratchIndirectCountOffset,
          "pool: VS params record dentro de draw-args region");
    auto eqCand = [](std::vector<uint32_t> a, std::vector<uint32_t> b) { return a == b; };
    Check(eqCand(ScratchPoolCandidatesMb(512), {512u, 128u, 96u, 72u}), "pool: candidatos 512");
    Check(eqCand(ScratchPoolCandidatesMb(128), {128u, 96u, 72u}), "pool: candidatos 128");
    Check(eqCand(ScratchPoolCandidatesMb(96), {96u, 72u}), "pool: candidatos 96");
    Check(eqCand(ScratchPoolCandidatesMb(72), {72u}), "pool: candidatos 72");
    Check(eqCand(ScratchPoolCandidatesMb(10), {72u}), "pool: candidatos 10");
    Check(eqCand(ScratchPoolCandidatesMb(9999), {512u, 128u, 96u, 72u}), "pool: candidatos 9999");

    // MESH_HYBRID_MAX_INFLIGHT y pacing.
    Check(MaxInflightFromEnv(nullptr, false) == 12u, "inflight: ausente -> 12");
    Check(MaxInflightFromEnv("", true) == 12u, "inflight: vacio -> 12");
    Check(MaxInflightFromEnv("  ", true) == 12u, "inflight: espacios -> 12");
    Check(MaxInflightFromEnv("0", true) == 0u, "inflight: 0 -> off");
    Check(MaxInflightFromEnv("off", true) == 0u && MaxInflightFromEnv("OFF", true) == 0u &&
              MaxInflightFromEnv("false", true) == 0u,
          "inflight: off/false -> 0");
    Check(MaxInflightFromEnv("1", true) == 1u, "inflight: 1");
    Check(MaxInflightFromEnv(" 12 ", true) == 12u, "inflight: 12 con espacios");
    Check(MaxInflightFromEnv("256", true) == 256u, "inflight: 256");
    Check(MaxInflightFromEnv("257", true) == 12u, "inflight: 257 -> default 12");
    Check(MaxInflightFromEnv("-1", true) == 12u, "inflight: -1 -> default 12");
    Check(MaxInflightFromEnv("abc", true) == 12u, "inflight: abc -> default 12");

    SetMaxInflightOverrideForTest(2);
    Check(MaxInflightSubmissions() == 2u, "inflight: override 2");
    SetMaxInflightOverrideForTest(0);
    Check(MaxInflightSubmissions() == 0u, "inflight: override 0");
    SetMaxInflightOverrideForTest(999);
    Check(MaxInflightSubmissions() == 256u, "inflight: override clamp 256");
    SetMaxInflightOverrideForTest(-1);
    const char* inflightEnv = std::getenv("MESH_HYBRID_MAX_INFLIGHT");
    Check(MaxInflightSubmissions() == MaxInflightFromEnv(inflightEnv, inflightEnv != nullptr),
          "inflight: override clear vuelve a env/default");

    Check(!InflightWaitTarget(4, 0, 12).has_value(), "wait: bajo tope sin espera");
    Check(!InflightWaitTarget(12, 0, 0).has_value(), "wait: cap 0 desactiva");
    Check(!InflightWaitTarget(12, 12, 12).has_value(), "wait: completed>=next");
    Check(!InflightWaitTarget(12, 20, 12).has_value(), "wait: completed>next");
    Check(!InflightWaitTarget(0, 0, 12).has_value(), "wait: fence_next 0");
    Check(InflightWaitTarget(12, 0, 12) == std::optional<uint64_t>{1u}, "wait: 12/0/12 -> 1");
    Check(InflightWaitTarget(13, 0, 12) == std::optional<uint64_t>{2u}, "wait: 13/0/12 -> 2");
    Check(InflightWaitTarget(5, 2, 2) == std::optional<uint64_t>{4u}, "wait: 5/2/2 -> 4");
    Check(InflightWaitTarget(3, 0, 1) == std::optional<uint64_t>{3u}, "wait: 3/0/1 -> 3");
    Check(InflightWaitTarget(~0ull, 0, 12) == std::optional<uint64_t>{~0ull - 11ull},
          "wait: saturacion u64 max");
    Check(!InflightWaitTarget(1, ~0ull, 12).has_value(), "wait: wrap completed max");

    // Upload ring: helpers v0.11+.
    const uint64_t pending[6] = {0ull, kUploadSlotReserved, 10ull, 5ull, 7ull, 50ull};
    uint64_t minFence = 0;
    Check(MinInflightUploadFence(pending, 6, 6ull, minFence) && minFence == 7ull,
          "upload: MinInflightUploadFence ignora completed y reserved");
    const uint64_t allCompleted[5] = {0ull, kUploadSlotReserved, 7ull, 5ull, 7ull};
    Check(!MinInflightUploadFence(allCompleted, 5, 7ull, minFence),
          "upload: sin fences > completed");
    Check(MinInflightUploadFence(pending, 6, 0ull, minFence) && minFence == 5ull,
          "upload: MinInflightUploadFence minimo real");
    const uint64_t noReserved[3] = {0ull, 4ull, 5ull};
    Check(UploadRingHasReserved(pending, 6), "upload: reserved detectado");
    Check(!UploadRingHasReserved(noReserved, 3), "upload: sin reserved");
    Check(!UploadRingHasReserved(nullptr, 3), "upload: null sin reserved");
    Check(!MinInflightUploadFence(nullptr, 3, 0ull, minFence), "upload: null sin fence");
}

void TestBitmapAndSequentialAllocators() {
    const uint64_t total = ScratchPoolTotalBytes(96);
    const uint32_t slotCount = ScratchPoolFastSlotCount(total);
    Check(slotCount == 749u, "bitmap: slotCount 749");
    uint64_t words[kScratchFastBitmapWords] = {};
    const size_t wordLen = kScratchFastBitmapWords;

    Check(ScratchSlotRunLen(0) == 1u && ScratchSlotRunLen(256) == 1u &&
              ScratchSlotRunLen(kScratchFastSlotStride) == 1u &&
              ScratchSlotRunLen(kScratchFastSlotStride + 1ull) == 2u,
          "bitmap: run_len bordes");
    const uint64_t hugeUsed = 5ull << 20;
    const uint32_t hugeRun = ScratchSlotRunLen(hugeUsed);
    Check(hugeRun == 80u && hugeRun > 64u, "bitmap: run_len 5 MiB = 80");

    std::vector<ScratchSlotAlloc> allocs;
    bool allOk = true;
    for (uint32_t i = 0; i < 32u; ++i) {
        uint32_t start = 0;
        if (!ScratchFastBitmapFindRun(words, wordLen, slotCount, 0, 1u, start)) {
            allOk = false;
            break;
        }
        ScratchFastBitmapMark(words, wordLen, start, 1u);
        if (!ScratchFastBitmapIsSet(words, wordLen, start)) allOk = false;
        const uint64_t base = static_cast<uint64_t>(start) * kScratchFastSlotStride;
        ScratchSlotAlloc a{};
        if (!TryAllocScratchAtBase(nullptr, 0, nullptr, 0, start, base, total, 256, 256, 0, true, false,
                                  0, a)) {
            allOk = false;
            break;
        }
        if (a.idxLo != base || a.extraLo != base + kScratchDrawArgsOffset ||
            a.trashLo != base + kScratchTrashOffset) {
            allOk = false;
        }
        for (const ScratchSlotAlloc& prev : allocs) {
            if (ScratchSlotConflictsWith(a, prev)) allOk = false;
            const uint64_t runLo = base;
            const uint64_t runHi = runLo + kScratchFastSlotStride;
            const uint64_t prevHi = prev.baseOffset + kScratchFastSlotStride;
            if (!(runHi <= prev.baseOffset || prevHi <= runLo)) allOk = false;
        }
        allocs.push_back(a);
    }
    Check(allOk && allocs.size() == 32u, "bitmap: 32 owners FAST disjuntos");
    Check((words[0] & 0xFFFFFFFFull) == 0xFFFFFFFFull, "bitmap: primeros 32 bits marcados");

    uint32_t startLarge = 0;
    Check(ScratchFastBitmapFindRun(words, wordLen, slotCount, 0, hugeRun, startLarge),
          "bitmap: run grande contiguo");
    Check(startLarge == 32u, "bitmap: run grande arranca en 32");
    ScratchFastBitmapMark(words, wordLen, startLarge, hugeRun);
    const uint64_t baseLarge = static_cast<uint64_t>(startLarge) * kScratchFastSlotStride;
    ScratchSlotAlloc largeAlloc{};
    Check(TryAllocScratchAtBase(nullptr, 0, nullptr, 0, startLarge, baseLarge, total, hugeUsed,
                               hugeUsed, 0, true, true, 0, largeAlloc) &&
              largeAlloc.idxHi == baseLarge + hugeUsed,
          "bitmap: alloc grande 5 MiB");
    for (const ScratchSlotAlloc& prev : allocs) {
        Check(!ScratchSlotConflictsWith(largeAlloc, prev), "bitmap: grande no solapa owners");
    }
    uint32_t nextFree = 0;
    Check(ScratchFastBitmapFindRun(words, wordLen, slotCount, 0, 1u, nextFree) &&
              nextFree == startLarge + hugeRun,
          "bitmap: siguiente slot tras run grande");
    uint32_t run3 = 0;
    Check(ScratchFastBitmapFindRun(words, wordLen, slotCount, 0, 3u, run3) &&
              run3 == startLarge + hugeRun,
          "bitmap: run de 3 tras run grande");
    const uint32_t usedSlots = 32u + hugeRun;
    uint32_t failStart = 0;
    Check(!ScratchFastBitmapFindRun(words, wordLen, slotCount, 0, slotCount - usedSlots + 1u, failStart),
          "bitmap: run demasiado grande rechazado");

    ScratchFastBitmapClear(words, wordLen, 7u, 3u);
    Check(!ScratchFastBitmapIsSet(words, wordLen, 7u) && !ScratchFastBitmapIsSet(words, wordLen, 9u) &&
              ScratchFastBitmapIsSet(words, wordLen, 10u),
          "bitmap: clear run medio");
    uint32_t r1 = 0;
    uint32_t r3 = 0;
    Check(ScratchFastBitmapFindRun(words, wordLen, slotCount, 0, 1u, r1) && r1 == 7u &&
              ScratchFastBitmapFindRun(words, wordLen, slotCount, 0, 3u, r3) && r3 == 7u,
          "bitmap: hueco medio reutilizable");
    ScratchFastBitmapClear(words, wordLen, startLarge, hugeRun);
    uint32_t rHuge = 0;
    Check(ScratchFastBitmapFindRun(words, wordLen, slotCount, 0, hugeRun, rHuge) &&
              rHuge == startLarge,
          "bitmap: run grande liberado");
    uint32_t hintHits = 0;
    Check(ScratchFastBitmapFindRun(words, wordLen, slotCount, 32u, 1u, hintHits) && hintHits == 32u,
          "bitmap: start_hint=32 devuelve 32");
    Check(!ScratchFastBitmapFindRun(words, wordLen, slotCount, slotCount, 1u, hintHits),
          "bitmap: hint fuera de rango");

    // Reuso same-CL flexible first-fit desde cursor.
    uint64_t words2[kScratchFastBitmapWords] = {};
    const ScratchSlotRun runs[4] = {{0, 3}, {4, 1}, {8, 2}, {12, 3}};
    for (const ScratchSlotRun& r : runs) ScratchFastBitmapMark(words2, wordLen, r.start, r.len);
    Check(ScratchFastReuseRunIndex(runs, 4, 0, 2, 16, words2, wordLen) == 0,
          "reuso: need=2 first-fit indice 0 (len3)");
    Check(ScratchFastReuseRunIndex(runs, 4, 0, 1, 16, words2, wordLen) == 0,
          "reuso: need=1 first-fit indice 0");
    Check(ScratchFastReuseRunIndex(runs, 4, 3, 2, 16, words2, wordLen) == 3,
          "reuso: cursor 3 need=2 -> indice 3");
    Check(ScratchFastReuseRunIndex(runs, 4, 1, 3, 16, words2, wordLen) == 3,
          "reuso: cursor 1 need=3 -> indice 3");
    Check(ScratchFastReuseRunIndex(runs, 4, 3, 4, 16, words2, wordLen) < 0,
          "reuso: need=4 sin candidato");
    ScratchFastBitmapClear(words2, wordLen, 0, 3);
    ScratchFastBitmapClear(words2, wordLen, 8, 2);
    Check(ScratchFastReuseRunIndex(runs, 4, 0, 2, 16, words2, wordLen) == 3,
          "reuso: bits libres invalidan runs 0 y 2");

    // Crecimiento same-CL.
    uint64_t gwords[kScratchFastBitmapWords] = {};
    ScratchFastBitmapMark(gwords, wordLen, 4, 1);
    uint32_t newLen = 0;
    Check(ScratchFastGrowRunLen(gwords, wordLen, 16, 4, 1, 3, newLen) && newLen == 3u,
          "grow: 4..7 libre -> len 3");
    ScratchFastBitmapMark(gwords, wordLen, 6, 1);
    Check(!ScratchFastGrowRunLen(gwords, wordLen, 16, 4, 1, 3, newLen),
          "grow: slot 6 ocupado impide len 3");
    Check(ScratchFastGrowRunLen(gwords, wordLen, 16, 4, 1, 2, newLen) && newLen == 2u,
          "grow: len 2 posible");
    Check(!ScratchFastGrowRunLen(gwords, wordLen, 16, 4, 3, 3, newLen),
          "grow: ya suficientemente grande");
    Check(!ScratchFastGrowRunLen(gwords, wordLen, 16, 4, 0, 2, newLen), "grow: oldLen 0");
    uint64_t tail[kScratchFastBitmapWords] = {};
    ScratchFastBitmapMark(tail, wordLen, 15, 1);
    Check(!ScratchFastGrowRunLen(tail, wordLen, 16, 15, 1, 2, newLen), "grow: fuera de limite");
    Check(ScratchFastBitmapRangeIsFree(tail, wordLen, 16, 0, 15) &&
              !ScratchFastBitmapRangeIsFree(tail, wordLen, 16, 0, 16) &&
              !ScratchFastBitmapRangeIsFree(tail, wordLen, 16, 14, 2),
          "bitmap: range_is_free");

    // Fragmentacion / free stats.
    uint64_t frag[kScratchFastBitmapWords] = {};
    ScratchFastBitmapMark(frag, wordLen, 0, 2);
    ScratchFastBitmapMark(frag, wordLen, 5, 2);
    ScratchFastBitmapMark(frag, wordLen, 10, 1);
    ScratchFastBitmapMark(frag, wordLen, 15, 2);
    uint32_t freeSlots = 0;
    uint32_t maxRun = 0;
    ScratchFastBitmapFreeStats(frag, wordLen, 20, freeSlots, maxRun);
    Check(freeSlots == 13u && maxRun == 4u, "fragmentacion: free=13 max_run=4");
    uint32_t fragStart = 0;
    Check(!ScratchFastBitmapFindRun(frag, wordLen, 20, 0, 5, fragStart),
          "fragmentacion: free>=need pero sin run contiguo");
    Check(!ScratchFastGrowRunLen(frag, wordLen, 20, 11, 2, 5, newLen),
          "fragmentacion: grow no fabrica run contiguo");

    // try_alloc_scratch_fast_seq: 8 items de 512 KiB llenan 4 MiB.
    constexpr uint64_t kWin = 4ull << 20;
    const uint64_t winBase = 3ull * kWin;
    const uint64_t usedIdx = 512ull << 10;
    ScratchSlotAlloc first{};
    Check(TryAllocScratchFastSeq(nullptr, 0, 3, winBase, kWin, total, usedIdx, 1ull << 20, 0, true,
                                 true, 0, first) &&
              first.baseOffset == winBase && first.idxLo == winBase &&
              first.idxHi == winBase + usedIdx &&
              first.extraHi - first.extraLo == kScratchDrawArgsRegionBytes,
          "fastseq: primer item ventana");
    std::vector<ScratchSlotAlloc> pending;
    pending.push_back(first);
    ScratchSlotAlloc prev = first;
    bool seqOk = true;
    for (uint32_t i = 1; i < 8u; ++i) {
        ScratchSlotAlloc a{};
        if (!TryAllocScratchFastSeq(pending.data(), pending.size(), 3, winBase, kWin, total, usedIdx,
                                    1ull << 20, 0, true, true, 0, a) ||
            a.baseOffset != winBase + static_cast<uint64_t>(i) * usedIdx) {
            seqOk = false;
            break;
        }
        if (ScratchSlotConflictsWith(a, prev) || a.idxLo < prev.idxHi) seqOk = false;
        pending.push_back(a);
        prev = a;
    }
    Check(seqOk && prev.idxHi == winBase + kWin, "fastseq: 8 items 512 KiB llenan 4 MiB");
    ScratchSlotAlloc ninth{};
    Check(!TryAllocScratchFastSeq(pending.data(), pending.size(), 3, winBase, kWin, total, usedIdx,
                                  1ull << 20, 0, true, true, 0, ninth),
          "fastseq: 9no item no cabe");
    ScratchSlotAlloc tiny{};
    ScratchSlotAlloc tiny2{};
    Check(TryAllocScratchFastSeq(nullptr, 0, 3, winBase, kWin, total, 256, 0, 0, true, false, 0, tiny) &&
              TryAllocScratchFastSeq(&tiny, 1, 3, winBase, kWin, total, 256, 0, 0, true, false, 0,
                                     tiny2) &&
              tiny2.baseOffset == winBase + 65'792ull && !ScratchSlotConflictsWith(tiny, tiny2) &&
              tiny2.extraLo >= tiny.extraHi && tiny2.extraLo >= tiny.trashHi,
          "fastseq: separacion 64 KiB + trash = 65792");
    ScratchSlotAlloc tooBig{};
    Check(!TryAllocScratchFastSeq(nullptr, 0, 3, winBase, kWin, total, kWin + 256, 0, 0, true, true,
                                  0, tooBig),
          "fastseq: item mayor que ventana rechazado");
    const uint64_t lastWin = 11ull * kWin;
    ScratchSlotAlloc one{};
    Check(TryAllocScratchFastSeq(nullptr, 0, 11, lastWin, kWin, total, 4ull << 20, 0, 0, true, true, 0,
                                 one) &&
              one.idxHi == kScratchCapBytes,
          "fastseq: ventana 44..48 MiB exacta");
    ScratchSlotAlloc oneMore{};
    Check(!TryAllocScratchFastSeq(&one, 1, 11, lastWin, kWin, total, 256, 0, 0, true, true, 0,
                                  oneMore),
          "fastseq: segundo item en 44..48 MiB rechazado");

    // Batch de fusion 32: items pequenos 48 KiB caben en 4 MiB y el 33 es BatchFull.
    const uint64_t batchWin = 2ull * kWin;
    const uint64_t smallIdx = 48ull << 10;
    const uint64_t step = (kScratchDrawArgsRegionBytes + kScratchTrashWriteBytes + 255ull) & ~255ull;
    std::vector<ScratchSlotAlloc> smallItems;
    bool smallOk = true;
    for (uint32_t si = 0; si < 32u; ++si) {
        if (ScratchBatchFull(smallItems.size(), kScratchFusionBatchCap)) smallOk = false;
        ScratchSlotAlloc a{};
        if (!TryAllocScratchFastSeq(smallItems.data(), smallItems.size(), 2, batchWin, kWin, total,
                                    smallIdx, smallIdx, 0, true, true, 0, a) ||
            a.baseOffset != batchWin + static_cast<uint64_t>(si) * step ||
            a.idxHi > batchWin + kWin) {
            smallOk = false;
            break;
        }
        if (!smallItems.empty() && ScratchSlotConflictsWith(a, smallItems.back())) smallOk = false;
        smallItems.push_back(a);
    }
    Check(smallOk && smallItems.size() == 32u && smallItems.back().idxHi <= batchWin + kWin &&
              smallItems.back().baseOffset + step <= batchWin + kWin,
          "fusion: 32 items pequenos caben en 4 MiB");
    Check(ScratchBatchFull(smallItems.size(), kScratchFusionBatchCap),
          "fusion: item 33 es BatchFull");

    // Batch de fusion 32: items grandes 512 KiB desbordan a fallback_seq.
    const uint64_t probeBase = 0ull;
    ScratchSlotAlloc probe{};
    Check(TryAllocScratchAtBase(nullptr, 0, nullptr, 0, 0, probeBase, total, kWin, kWin, 0, true, true,
                                0, probe),
          "fusion: probe ventana completa");
    std::vector<ScratchSlotAlloc> large;
    large.reserve(32);
    int fallbackCount = 0;
    bool largeOk = true;
    const uint64_t maxBase = ScratchPoolBaseMax(total);
    for (uint32_t bi = 0; bi < 32u; ++bi) {
        ScratchSlotAlloc a{};
        bool ok = TryAllocScratchFastSeq(large.data(), large.size(), bi, 0, kWin, total, usedIdx,
                                         usedIdx, 0, true, true, 0, a);
        if (!ok) {
            ok = TryAllocScratchFallbackSeq(large.data(), large.size(), bi, kWin, maxBase, total,
                                            usedIdx, usedIdx, 0, true, true, 0, a);
            if (ok) ++fallbackCount;
        }
        if (!ok) {
            largeOk = false;
            break;
        }
        if (fallbackCount > 0 && ScratchSlotConflictsWith(a, probe)) largeOk = false;
        large.push_back(a);
    }
    Check(largeOk && large.size() == 32u && fallbackCount >= 24,
          "fusion: 32 items grandes desbordan a fallback");
    for (size_t li = 0; li < large.size() && largeOk; ++li) {
        if (large[li].extraHi - large[li].extraLo != kScratchDrawArgsRegionBytes) largeOk = false;
        if (large[li].idxHi > kScratchCapBytes) largeOk = false;
        for (size_t lj = li + 1; lj < large.size(); ++lj) {
            if (ScratchSlotConflictsWith(large[li], large[lj])) largeOk = false;
        }
    }
    Check(largeOk, "fusion: items fallback disjuntos dentro de arena 48 MiB");

    // Base dedicada index-only grande (> slot count) en 96 y 72 MiB.
    auto dedicated = [](uint64_t poolTotal, uint64_t used, uint64_t* outBase) {
        uint64_t base = 0;
        if (!FindFreeScratchBase(nullptr, 0, nullptr, 0, nullptr, 0, 0, ScratchPoolBaseMax(poolTotal),
                                 poolTotal, used, used, 0, true, true, 0, base)) {
            return false;
        }
        ScratchSlotAlloc a{};
        if (!TryAllocScratchAtBase(nullptr, 0, nullptr, 0, 0, base, poolTotal, used, used, 0, true, true,
                                   0, a) ||
            a.idxLo != base || a.idxHi != base + used) {
            return false;
        }
        if (outBase) *outBase = base;
        return true;
    };
    const uint64_t used750 = 750ull * kScratchFastSlotStride;
    uint64_t base750 = 0;
    Check(used750 <= kScratchCapBytes && ScratchSlotRunLen(used750) == 750u &&
              dedicated(total, used750, &base750) && base750 == 0ull,
          "dedicated: 750 slots caben en 96 MiB (base 0)");
    const uint64_t total72 = ScratchPoolTotalBytes(72);
    const uint64_t used367 = 367ull * kScratchFastSlotStride;
    uint64_t base367 = 0;
    Check(ScratchPoolFastSlotCount(total72) == 366u && ScratchSlotRunLen(used367) == 367u &&
              dedicated(total72, used367, &base367),
          "dedicated: 367 slots caben en 72 MiB");
    uint64_t baseToo = 0;
    Check(!dedicated(total, kScratchCapBytes + 256, &baseToo),
          "dedicated: > 48 MiB rechazado por tamano");
}

void TestV01016ScratchOccupancyAndReuse() {
    const uint64_t total = ScratchPoolTotalBytes(96);

    // 1) Occupied con solo owners unsubmitted falla rapido (<3 ms) y registra diag.
    {
        void* devKey = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610001ull));
        void* clPtr = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610011ull));
        DebugDestroyEmuDeviceForTest(devKey);
        track::OnCmdDestroyed(clPtr);
        DebugCreateScratchEmuDeviceForTest(devKey, total, 32u);
        auto s = track::GetClState(clPtr);
        if (s) {
            s->id = 0x1111ull;
            s->emuScratchGen = 1ull;
        }
        ScratchByteRange asRange = {0ull, total};
        DebugPushScratchOwnerForTest(devKey, 0x2222ull, 1ull, 2u, 0ull, 0u, 0u, &asRange, 1u, nullptr,
                                     0u);
        ScratchSlotAlloc out{};
        const auto started = std::chrono::steady_clock::now();
        const bool okAlloc = DebugAllocClScratchItemForTest(devKey, clPtr, false, 21'570'048ull,
                                                            21'570'048ull, 0ull, false, 32ull, out);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        Check(!okAlloc, "v01016: owner AS ajeno unsubmitted produce fallo");
        Check(elapsed.count() < 3, "v01016: fallo rapido sin sleep (<3 ms)");
        ScratchAllocDiag diag{};
        Check(TakeScratchAllocDiag(diag), "v01016: diag scratch disponible");
        Check(diag.neededBytes == 21'570'048ull && diag.freeSlots == 749u && diag.maxRun == 749u,
              "v01016: diag needed/free/max_run exactos");
        DebugDestroyEmuDeviceForTest(devKey);
        track::OnCmdDestroyed(clPtr);
    }

    // 2) Reuso FALLBACK cross-CL (base 0) y reemplazo de footprint del owner.
    {
        void* devKey = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610002ull));
        void* cl1Ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610021ull));
        void* cl2Ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610022ull));
        DebugDestroyEmuDeviceForTest(devKey);
        track::OnCmdDestroyed(cl1Ptr);
        track::OnCmdDestroyed(cl2Ptr);
        DebugCreateScratchEmuDeviceForTest(devKey, total, 32u);
        auto s1 = track::GetClState(cl1Ptr);
        auto s2 = track::GetClState(cl2Ptr);
        if (s1) {
            s1->id = 10ull;
            s1->emuScratchGen = 1ull;
        }
        if (s2) {
            s2->id = 20ull;
            s2->emuScratchGen = 1ull;
        }
        ScratchSlotAlloc a1{};
        ScratchSlotAlloc a2{};
        Check(DebugAllocClScratchItemForTest(devKey, cl1Ptr, false, 21'570'048ull, 21'570'048ull, 0,
                                             false, 32ull, a1) &&
                  a1.baseOffset == 0ull,
              "v01016: CL1 fallback base 0");
        Check(DebugAllocClScratchItemForTest(devKey, cl2Ptr, false, 21'570'048ull, 21'570'048ull, 0,
                                             false, 32ull, a2) &&
                  a2.baseOffset == 0ull,
              "v01016: CL2 reusa fallback base 0");
        if (s2) s2->pendingAllocs.push_back(a2);
        ScratchSlotAlloc a2b{};
        Check(DebugAllocClScratchItemForTest(devKey, cl2Ptr, false, 21'570'048ull, 21'570'048ull, 0,
                                             false, 32ull, a2b),
              "v01016: segundo item pendiente CL2 cabe");
        Check(a2b.baseOffset != 0ull && !ScratchSlotConflictsWith(a2, a2b),
              "v01016: segundo item pendiente CL2 disjunto");
        bool reuseOk = true;
        for (uint64_t k = 0; k < 8u; ++k) {
            ScratchSlotAlloc a{};
            const uint64_t sz = 1'048'576ull + k * 4096ull;
            if (!DebugAllocClScratchItemForTest(devKey, cl1Ptr, false, sz, sz, 0ull, false, 32ull,
                                                a) ||
                a.baseOffset != 0ull) {
                reuseOk = false;
                break;
            }
        }
        Check(reuseOk, "v01016: CL1 reusa base 0 secuencialmente");
        const size_t rangeCount = DebugScratchOwnerRangeCountForTest(devKey, 10ull, 1u);
        Check(rangeCount > 0u && rangeCount <= 2u,
              "v01016: owner FALLBACK reemplaza rangos (no acumula historial)");
        DebugDestroyEmuDeviceForTest(devKey);
        track::OnCmdDestroyed(cl1Ptr);
        track::OnCmdDestroyed(cl2Ptr);
    }

    // 3) Helpers de conflicto ignoran FALLBACK legacy y conservan FAST y AS.
    {
        void* devKey = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610003ull));
        DebugDestroyEmuDeviceForTest(devKey);
        DebugCreateScratchEmuDeviceForTest(devKey, total, 32u);
        ScratchSlotAlloc alloc{};
        Check(TryAllocScratchAtBase(nullptr, 0, nullptr, 0, 0, 0ull, total, 4096ull, 4096ull, 0ull,
                                    true, false, 0ull, alloc),
              "v01016: alloc de prueba");
        ScratchByteRange fallbackRange = {0ull, 65'536ull};
        DebugPushScratchOwnerForTest(devKey, 77ull, 1ull, 1u, 0ull, 0u, 0u, &fallbackRange, 1u, nullptr,
                                     0u);
        Check(!DebugScratchConflictsOtherForTest(devKey, 11ull, alloc),
              "v01016: conflict other ignora FALLBACK legacy");
        Check(!DebugScratchConflictsForeignAsForTest(devKey, 11ull, alloc),
              "v01016: conflict AS ignora FALLBACK legacy");
        Check(!DebugHasForeignFastConflictOwnerForTest(devKey, 11ull),
              "v01016: hasForeignFast ignora FALLBACK legacy");
        Check(!DebugScratchConflictsLegacyOrForeignForTest(devKey, 11ull, alloc),
              "v01016: legacyOrForeign ignora FALLBACK legacy");
        Check(!DebugScratchExtensionConflictsForTest(devKey, 11ull, 0ull, 65'536ull),
              "v01016: extension ignora FALLBACK legacy");

        ScratchByteRange fastRange = {0ull, 65'792ull};
        DebugPushScratchOwnerForTest(devKey, 88ull, 1ull, 0u, 0ull, 0u, 1u, &fastRange, 1u, nullptr,
                                     0u);
        Check(DebugHasForeignFastConflictOwnerForTest(devKey, 11ull),
              "v01016: hasForeignFast detecta FAST slot run");
        Check(DebugScratchConflictsOtherForTest(devKey, 11ull, alloc),
              "v01016: conflict other detecta FAST");
        Check(!DebugScratchConflictsForeignAsForTest(devKey, 11ull, alloc),
              "v01016: conflict AS no cuenta FAST");
        Check(DebugScratchConflictsLegacyOrForeignForTest(devKey, 11ull, alloc),
              "v01016: legacyOrForeign detecta FAST");
        Check(DebugScratchExtensionConflictsForTest(devKey, 11ull, 0ull, 65'536ull),
              "v01016: extension detecta FAST");

        ScratchByteRange asRange = {0ull, total};
        DebugPushScratchOwnerForTest(devKey, 99ull, 1ull, 2u, 0ull, 0u, 0u, &asRange, 1u, nullptr,
                                     0u);
        Check(DebugScratchConflictsForeignAsForTest(devKey, 11ull, alloc),
              "v01016: conflict AS detecta AS ajeno");
        DebugRemoveScratchOwnersForClForTest(devKey, 99ull);
        DebugPushScratchOwnerForTest(devKey, 11ull, 1ull, 2u, 0ull, 0u, 0u, &asRange, 1u, nullptr,
                                     0u);
        Check(!DebugScratchConflictsForeignAsForTest(devKey, 11ull, alloc),
              "v01016: AS propio permitido para su CL");
        DebugDestroyEmuDeviceForTest(devKey);
    }

    // 4) Draw index-only grande (> slots del bitmap) usa base dedicada.
    {
        void* devKey = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610004ull));
        void* clPtr = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610041ull));
        DebugDestroyEmuDeviceForTest(devKey);
        track::OnCmdDestroyed(clPtr);
        DebugCreateScratchEmuDeviceForTest(devKey, total, 32u);
        auto s = track::GetClState(clPtr);
        if (s) {
            s->id = 44ull;
            s->emuScratchGen = 1ull;
        }
        const uint64_t used = 750ull * kScratchFastSlotStride;
        ScratchSlotAlloc out{};
        Check(DebugAllocClScratchItemForTest(devKey, clPtr, true, used, 0ull, 0ull, true, 0ull, out) &&
                  out.baseOffset == 0ull && out.idxLo == 0ull && out.idxHi == used,
              "v01016: base dedicada index-only 750 slots");
        DebugDestroyEmuDeviceForTest(devKey);
        track::OnCmdDestroyed(clPtr);
    }
}

void TestIndirectBindingAndCapture() {
    using namespace mh::emu;
    const uint64_t zeroVa = 0x1000ull;
    const uint64_t markerVa = 0x1000ull + 256ull;
    const uint64_t scratchItemVa = 0x200000ull;
    const uint64_t meshVa = 0x300000ull;
    const IndirectVariantBinding fast =
        IndirectFastBinding(true, zeroVa, markerVa, scratchItemVa, meshVa);
    Check(fast.off[0] == 0u && fast.off[1] == 0u && fast.off[2] == 0u && fast.off[3] == 1u &&
              fast.off[4] == 0u && fast.off[5] == 0u,
          "v01012: IndirectFastBinding FAST offset [0,0,0,1,0,0]");
    Check(fast.offVa == markerVa, "v01012: IndirectFastBinding FAST offVa=marker");
    Check(fast.gfxArgsVa == scratchItemVa + kScratchEmuVsParamsOffset,
          "v01012: IndirectFastBinding FAST gfxArgsVA=scratch+params");
    const IndirectVariantBinding fb =
        IndirectFastBinding(false, zeroVa, markerVa, scratchItemVa, meshVa);
    Check(fb.off[0] == 0u && fb.off[1] == 0u && fb.off[2] == 0u && fb.off[3] == 0u &&
              fb.off[4] == 0u && fb.off[5] == 0u,
          "v01012: IndirectFastBinding FALLBACK offsets cero");
    Check(fb.offVa == zeroVa && fb.gfxArgsVa == meshVa,
          "v01012: IndirectFastBinding FALLBACK zeroVa/meshVa");

    // Capture skip_reason + diag scratch (needed/free/max_run).
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path(ec) / ("mh_v01016_runtime_cap_" + std::to_string(stamp));
    if (ec) return;
    fs::remove_all(dir, ec);
    if (!mh::LogInit(dir.wstring(), false, false, std::wstring(), true)) {
        Check(false, "capture: LogInit capture=true");
        return;
    }
    void* devKey = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610005ull));
    void* clPtr = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAC1610051ull));
    DebugDestroyEmuDeviceForTest(devKey);
    track::OnCmdDestroyed(clPtr);
    DebugCreateScratchEmuDeviceForTest(devKey, ScratchPoolTotalBytes(96), 32u);
    auto s = track::GetClState(clPtr);
    if (s) {
        s->id = 0x1111ull;
        s->emuScratchGen = 1ull;
    }
    ScratchByteRange asRange = {0ull, ScratchPoolTotalBytes(96)};
    DebugPushScratchOwnerForTest(devKey, 0x2222ull, 1ull, 2u, 0ull, 0u, 0u, &asRange, 1u, nullptr, 0u);
    ScratchSlotAlloc out{};
    (void)DebugAllocClScratchItemForTest(devKey, clPtr, false, 21'570'048ull, 21'570'048ull, 0ull,
                                         false, 32ull, out);
    track::OnCmdDispatchMesh(clPtr, 1u, 1u, 1u, false, "scratch_alloc_failed");
    mh::LogFlushBestEffort();
    std::string capture;
    {
        std::ifstream in(dir / "capture.jsonl", std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        capture = ss.str();
    }
    Check(capture.find("\"skip_reason\":\"scratch_alloc_failed\"") != std::string::npos,
          "capture: dispatch_mesh registra skip_reason");
    Check(capture.find("\"needed_bytes\":21570048") != std::string::npos &&
              capture.find("\"free_slots\":749") != std::string::npos &&
              capture.find("\"max_run\":749") != std::string::npos,
          "capture: diag scratch needed/free/max_run en JSON");
    Check(capture.find("\"emulated\":false") != std::string::npos,
          "capture: dispatch_mesh registra emulated=false");

    DebugDestroyEmuDeviceForTest(devKey);
    track::OnCmdDestroyed(clPtr);
    (void)mh::LogInit(L"", false, false, std::wstring(), false);
    fs::remove_all(dir, ec);
    mh::LogShutdownNoJoin();
}

}  // namespace

int test_v01016_runtime_main() {
    g_failures = 0;
    TestPoolAndInflightParsers();
    TestBitmapAndSequentialAllocators();
    TestV01016ScratchOccupancyAndReuse();
    TestIndirectBindingAndCapture();
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_v01016_runtime\n", g_failures);
        return 1;
    }
    std::printf("test_v01016_runtime: OK\n");
    return 0;
}
