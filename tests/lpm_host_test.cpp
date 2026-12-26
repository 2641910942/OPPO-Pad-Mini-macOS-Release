// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit tests for OPD2515 B5 Deep Sleep & DDR/LLCC policy (Opd2515LpmProto.h).
#include <cstdio>
#include <cstdlib>
#include "Opd2515LpmProto.h"

using namespace opd2515_lpm;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

static void testPsciOsiSelection() {
    uint64_t pops[8];
    const uint64_t now = 1000000ULL;
    const uint64_t resCl5 = 9144ULL;
    const uint64_t resSs3 = 10150ULL;
    for (int i = 0; i < 8; ++i) pops[i] = now + 20000ULL;

    // OSI disabled or mode < 2 -> always C4 (1).
    CHECK(selectPsciOsiState(3u, false, true, 0x3fu, 0xc0u, 0xffu, pops, now, resCl5, resSs3) == 1u);
    CHECK(selectPsciOsiState(1u, true,  true, 0x3fu, 0xc0u, 0xffu, pops, now, resCl5, resSs3) == 1u);

    // Partial cluster0 idle -> C4 (not last man!).
    CHECK(selectPsciOsiState(2u, true, false, 0x3fu, 0xc0u, 0x1fu, pops, now, resCl5, resSs3) == 1u);
    // All 6 Perf CPUs idle -> CL5 (2).
    CHECK(selectPsciOsiState(2u, true, false, 0x3fu, 0xc0u, 0x3fu, pops, now, resCl5, resSs3) == 2u);
    // One Perf CPU waking in 5000 us (< 9144 us) -> C4 (1).
    pops[2] = now + 5000ULL;
    CHECK(selectPsciOsiState(2u, true, false, 0x3fu, 0xc0u, 0x3fu, pops, now, resCl5, resSs3) == 1u);
    pops[2] = now + 20000ULL;

    // Cluster1 (Prime, cpu6..7) only -> CL5 when both idle, even if cluster0 awake.
    CHECK(selectPsciOsiState(2u, true, true, 0x3fu, 0xc0u, 0x40u, pops, now, resCl5, resSs3) == 1u);
    CHECK(selectPsciOsiState(2u, true, true, 0x3fu, 0xc0u, 0xc0u, pops, now, resCl5, resSs3) == 2u);

    // Incomplete cluster mask seen (e.g. only 1 prime CPU seen during boot) -> refuse CL5.
    CHECK(selectPsciOsiState(2u, true, true, 0x3fu, 0x40u, 0x40u, pops, now, resCl5, resSs3) == 1u);

    // SS3 requires mode >= 3, all 8 CPUs idle, and min_pop >= 10150 us.
    CHECK(selectPsciOsiState(3u, true, true, 0x3fu, 0xc0u, 0xc0u, pops, now, resCl5, resSs3) == 2u);
    CHECK(selectPsciOsiState(3u, true, true, 0x3fu, 0xc0u, 0xffu, pops, now, resCl5, resSs3) == 3u);
    // One Perf CPU waking in 9500 us (>= CL5, < SS3) -> drops to CL5 (2).
    pops[0] = now + 9500ULL;
    CHECK(selectPsciOsiState(3u, true, true, 0x3fu, 0xc0u, 0xffu, pops, now, resCl5, resSs3) == 2u);
}

static void testDdrFloorsAnd4cc() {
    auto d0 = clampDdrSleepPair(0u);
    CHECK(d0.mcKbps == 0u && d0.shKbps == 0u);
    auto d1 = clampDdrSleepPair(1000000u); // clamped to 2188800 MC0, 4512000 SH0
    CHECK(d1.mcKbps == kDdrMinSleepMcKbps && d1.shKbps == kDdrMinSleepShKbps);
    auto d2 = clampDdrSleepPair(8171875u);
    CHECK(d2.mcKbps == 8171875u && d2.shKbps == 8171875u);

    CHECK(!isLitDdrVoteAllowed(4800000u, 0u)); // refused before SwapEnd
    CHECK(!isLitDdrVoteAllowed(2500000u, 5u)); // refused below min LLCC OPP
    CHECK(isLitDdrVoteAllowed(4512000u, 1u));
    CHECK(isLitDdrVoteAllowed(16500000u, 1u));
    CHECK(!isLitDdrVoteAllowed(99999999u, 1u));

    // 'apss' = 0x73737061 LE
    CHECK(isPrintable4cc(0x73737061u));
    CHECK(isPrintable4cc(0x20726464u)); // 'ddr '
    CHECK(!isPrintable4cc(0u));
    CHECK(!isPrintable4cc(0xffffffffu));
    CHECK(!isPrintable4cc(0x00737061u));
    CHECK(qtimerTicksToMs(19200000ULL) == 1000ULL);
}

static void testQuiet() {
    QuietState st = {};
    CHECK(!quietStep(st, 5000u, 0u, false, false));            // starts as "something is going on"
    CHECK(!quietStep(st, 5990u, 50u, false, false));
    CHECK(quietStep(st, 6000u, 50u, false, false));
    CHECK(quietStep(st, 6016u, 800u, false, false));           // one short job does not end it
    CHECK(!quietStep(st, 6032u, 950u, false, false));          // a core busy for a whole tick does
    uint64_t t = 6032u;
    unsigned n = 0u;
    do { t += 12u; ++n; } while (!quietStep(st, t, 50u, false, false) && n < 1000u);
    CHECK(t - 6032u >= kQuietLoadMs && t - 6032u < kQuietLoadMs + 200u);
    CHECK(!quietStep(st, t + 12u, 50u, true, false));          // input: at once, back after a second
    CHECK(!quietStep(st, t + 900u, 50u, false, false) && quietStep(st, t + 1012u, 50u, false, false));
    CHECK(!quietStep(st, t + 1024u, 50u, false, true));        // display off: the drivers have their own pace there
    n = 0u;
    t += 5000u;
    (void)quietStep(st, t, 0u, false, false);
    while (quietStep(st, t += 12u, 600u, false, false) && n < 1000u) ++n;
    CHECK(n < 16u);                                            // lasting load below a full core ends it too

    CHECK(quietDelayMs(true, 1015u, 1010u, 1u) == 9u && quietDelayMs(true, 1024u, 1020u, 1u) == 16u);
    CHECK(quietDelayMs(false, 1015u, 1010u, 1u) == 0u);
    CHECK(quietDelayMs(true, 1109u, 1010u, 1u) != 0u && quietDelayMs(true, 1110u, 1010u, 1u) == 0u);   // the governor has stopped
}

// Counts the moments at which any poller wakes the processors in ten seconds.
static unsigned wakes(bool quiet) {
    static const struct { unsigned ownMs, steps; } p[] = {{16u, 4u}, {8u, 1u}, {4u, 2u}, {80u, 16u}, {100u, 16u}};   // GPU, Wi-Fi, USB network, DP audio, DP
    uint64_t due[5] = {1u, 2u, 3u, 7u, 11u};
    unsigned n = 0u;
    for (uint64_t ms = 0u; ms < 10000u; ++ms) {
        bool any = false;
        for (unsigned i = 0u; i < 5u; ++i) {
            if (due[i] != ms) continue;
            any = true;
            const uint32_t q = quietDelayMs(quiet, ms, ms, p[i].steps);
            due[i] = ms + (q != 0u ? q : p[i].ownMs);
        }
        n += any ? 1u : 0u;
    }
    return n;
}

static void testSharedGrid() {
    const unsigned own = wakes(false), grid = wakes(true);
    std::printf("  wakes in 10 s: %u with periods of their own, %u on the grid\n", own, grid);
    CHECK(own >= 2500u && grid <= 10000u / kQuietGridMs + 6u);   // on the grid: at most one per step, plus the first of each
}

int main() {
    testPsciOsiSelection();
    testDdrFloorsAnd4cc();
    testQuiet();
    testSharedGrid();
    std::printf("lpm_host_test: ALL PASS (4/4 suites)\n");
    return 0;
}
