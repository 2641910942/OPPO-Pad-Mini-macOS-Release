// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515AuxProto.h.

#include <cassert>
#include <cstdio>

#include "../board/opd2515/package/Opd2515AuxProto.h"

using namespace opd2515_aux;

namespace {

void testRtcLogic() {
    assert(rtcDualReadStable(100u, 100u));
    assert(rtcDualReadStable(100u, 101u));
    assert(!rtcDualReadStable(100u, 102u));

    const uint32_t rtcSec = 50000u;
    const uint64_t targetUnix = 1797400000ULL; // 2026-12-16
    assert(rtcClassifyCell(0u, rtcSec) == kRtcCellEmpty);
    assert(rtcClassifyCell(0x12345678u, rtcSec) == kRtcCellForeign);

    uint32_t cell = 0u;
    // Refuse overwriting foreign cell!
    assert(!rtcComputeNewCell(rtcSec, targetUnix, 0x12345678u, &cell));
    // Accept writing into empty cell
    assert(rtcComputeNewCell(rtcSec, targetUnix, 0u, &cell));
    assert(cell == static_cast<uint32_t>(targetUnix - rtcSec));
    assert(rtcClassifyCell(cell, rtcSec) == kRtcCellValid);

    uint64_t wall = 0u;
    assert(rtcComputeWallSeconds(rtcSec + 3600u, cell, &wall));
    assert(wall == targetUnix + 3600ULL);
    // Allow updating existing valid offset cell
    uint32_t cell2 = 0u;
    assert(rtcComputeNewCell(rtcSec + 3600u, targetUnix + 3660ULL, cell, &cell2));
    assert(cell2 == cell + 60u);
}

void testRtcBuildDateFloor() {
    // Expected values: UTC midnight of the civil date (calendar.timegm) minus 86400.
    assert(rtcParseCompileDateFloor("Dec 25 2026") == 1798070400ULL);
    assert(rtcParseCompileDateFloor("Jan  1 2026") == 1767139200ULL);
    assert(rtcParseCompileDateFloor("Feb 29 2028") == 1835308800ULL);
    assert(rtcParseCompileDateFloor("Mar  1 2028") == 1835395200ULL);
    // SOURCE_DATE_EPOCH=0, lower bound, localized, day-first, empty and null input.
    static const char *const kBadDates[] = {
        "Jan  1 1970", "Jan  1 2024", "2026年12月25日", "25 Dec 2026", ""
    };
    for (const char *bad : kBadDates) {
        assert(rtcParseCompileDateFloor(bad) == kRtcMinValidUnix);
    }
    assert(rtcParseCompileDateFloor(nullptr) == kRtcMinValidUnix);

    const uint64_t floorSec = 1798070400ULL;
    uint64_t wall = 0u;
    assert(rtcResolveWallSeconds(false, 50000u, 1798150000u, floorSec, wall) == kRtcWallFloorReadFail && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 0u, floorSec, wall) == kRtcWallFloorBadCell && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 0x12345678u, floorSec, wall) == kRtcWallFloorBadCell && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 1767225600u, floorSec, wall) == kRtcWallFloorStale && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 1798150000u, floorSec, wall) == kRtcWallHardware && wall == 1798200000ULL);
}

void testChargeLimit() {
    ChargeLimitState st = {};
    chargeLimitInit(st, true, 80u);
    assert(st.limitPct == 80u);
    assert(!st.paused);

    // Below 80 -> no action
    assert(chargeLimitEval(st, true, true, 79u, false) == kChgActionNone);
    // Hit 80 -> pause
    assert(chargeLimitEval(st, true, true, 80u, false) == kChgActionPause);
    assert(st.paused);
    // Hysteresis: 78, 76 stay paused
    assert(chargeLimitEval(st, true, true, 78u, false) == kChgActionNone);
    assert(chargeLimitEval(st, true, true, 76u, false) == kChgActionNone);
    // Drop to 75 -> resume
    assert(chargeLimitEval(st, true, true, 75u, false) == kChgActionResume);
    {   // the owner's own distance below the limit
        ChargeLimitState own = {};
        chargeLimitInit(own, true, 80u);
        own.gapPct = 20u;
        assert(chargeLimitEval(own, true, true, 80u, false) == kChgActionPause);
        assert(chargeLimitEval(own, true, true, 61u, false) == kChgActionNone);
        assert(chargeLimitEval(own, true, true, 60u, false) == kChgActionResume);
    }
    assert(!st.paused);
    // Pause again at 82, then unplug -> auto-resume
    assert(chargeLimitEval(st, true, true, 82u, false) == kChgActionPause);
    assert(chargeLimitEval(st, true, false, 82u, false) == kChgActionResume);
    assert(!st.paused);
    // Pause again, then disable -> auto-resume
    assert(chargeLimitEval(st, true, true, 85u, false) == kChgActionPause);
    st.enabled = false;
    assert(chargeLimitEval(st, true, true, 85u, false) == kChgActionResume);
    assert(st.pauseCount == 3u && st.resumeCount == 3u);

    // "Run from the charger": paused at any charge from 25 % on, charged below 20 %, never without the charger
    chargeLimitInit(st, false, 80u);
    st.bypass = true;
    assert(chargeLimitEval(st, true, true, 24u, false) == kChgActionNone);
    assert(chargeLimitEval(st, true, true, 40u, false) == kChgActionPause);
    assert(chargeLimitEval(st, true, true, 22u, false) == kChgActionNone && st.paused);
    assert(chargeLimitEval(st, true, true, 19u, false) == kChgActionResume);
    assert(chargeLimitEval(st, true, true, 60u, false) == kChgActionPause);
    assert(chargeLimitEval(st, true, false, 60u, false) == kChgActionResume);
    assert(chargeLimitEval(st, true, true, 60u, false) == kChgActionPause);
    st.bypass = false;
    assert(chargeLimitEval(st, true, true, 60u, false) == kChgActionResume);
}

void testAutoBrightness() {
    AutoBrightnessState st = {};
    autoBrightnessInit(st, 55u);
    st.enabled = true;

    // One room (about 22 lux), measured at 20/40/60/80% panel level
    const struct { uint32_t pct; int32_t raw; } kRoom[] = {
        { 5u, 22465 }, { 20u, 26805 }, { 40u, 40492 }, { 60u, 64083 }, { 80u, 101479 }
    };
    for (const auto &r : kRoom) {
        const int32_t comp = compensateUnderOledLux(r.raw, r.pct);
        assert(comp > 21000 && comp < 25000);
    }
    assert(compensateUnderOledLux(10000, 50u) == 0);
    assert(compensateUnderOledLux(200000, 100u) == 71000);
    // A reading at or below zero is dark, and the subtraction cannot overflow
    assert(compensateUnderOledLux(0, 55u) == 0);
    assert(compensateUnderOledLux(INT32_MIN, 100u) == 0);
    assert(luxToBrightnessPct(0) == 8u);
    assert(luxToBrightnessPct(200000) == 46u);
    assert(luxToBrightnessPct(5000000) == 100u);

    // Bright outdoor spike -> steps up smoothly (+4%/step every >=250ms)
    uint32_t out = 0u;
    assert(autoBrightnessUpdate(st, 5000000, 55u, 1000u, &out));
    assert(out == 59u);
    // Too soon (100ms later) -> throttled
    assert(!autoBrightnessUpdate(st, 5000000, 59u, 1100u, &out));
    // 300ms later -> next step
    assert(autoBrightnessUpdate(st, 5000000, 59u, 1300u, &out));
    assert(out == 63u);

    // Dark room -> steps down slower (-2%/step every >=500ms)
    assert(!autoBrightnessUpdate(st, 5000, 63u, 1600u, &out));
    assert(autoBrightnessUpdate(st, 5000, 63u, 1900u, &out));
    assert(out == 61u);
}

void testHallCover() {
    HallCoverState st = {};
    hallCoverInit(st, true);

    // First sample = open (1000 milli) -> init only, no action
    assert(hallCoverUpdate(st, 1000, 1000u) == kHallActionNone);
    assert(st.initialized && !st.closed);
    // Bounce within 150ms -> ignored
    assert(hallCoverUpdate(st, 0, 1050u) == kHallActionNone);
    // Valid close after >=150ms -> sleep
    assert(hallCoverUpdate(st, 0, 1200u) == kHallActionCloseSleep);
    assert(st.closed && st.closeCount == 1u);
    // Repeated closed -> no-op
    assert(hallCoverUpdate(st, 0, 1500u) == kHallActionNone);
    // Valid open -> wake
    assert(hallCoverUpdate(st, 1000, 2000u) == kHallActionOpenWake);
    assert(!st.closed && st.openCount == 1u);
}

} // namespace

int main() {
    testRtcLogic();
    testRtcBuildDateFloor();
    testChargeLimit();
    testAutoBrightness();
    testHallCover();
    std::printf("PASS: aux_host_test (5/5 suites: A7 RTC cell guard + build-date floor, A3.3 80%% charge limit, A2.3 auto-brightness, A2.4 hall cover + ASan/UBSan)\n");
    return 0;
}
