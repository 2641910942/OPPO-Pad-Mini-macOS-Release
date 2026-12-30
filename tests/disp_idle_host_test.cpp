// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include "../board/opd2515/package/Opd2515DispIdle.h"
using namespace opd2515_dispidle;
constexpr uint32_t kNever = 0xffffffffu;

// A still picture for five seconds at the selected rate: the slow refresh begins first, the panel's low rate follows, as in the driver.
static void stillPicture(uint32_t userHz, uint32_t lowHz) {
    State s{}; Autoref a{}; Want w{};
    uint32_t t = 1000u, f = 7u, panel = userHz, reg = 0x80000001u, refresh = 10u, writes = 0u;
    bool slowBeforeLow = false;
    auto round = [&](uint32_t inputAgoMs) {
        t += 12u;
        w = step(s, t, f, inputAgoMs, false);
        const uint32_t v = autorefStep(a, w.slowRefresh, reg, panel, refresh);
        if (v != 0u) { reg = v; ++writes; }
        if (a.slow != 0u && !w.lowRate) slowBeforeLow = true;
        panel = w.lowRate ? lowHz : userHz;                          // the worker is done before the next round
    };
    for (uint32_t i = 0; i < 20u; ++i) round(kNever);
    assert(reg == 0x80000001u && writes == 0u);                       // 240 ms: nothing yet
    for (uint32_t i = 0; i < 400u; ++i) round(kNever);
    assert(slowBeforeLow && panel == lowHz);
    assert((reg & kAutorefEnable) != 0u && panel / (reg & 0xffffu) == 10u);   // ten transfers a second at the rate the panel has now
    assert(writes == (userHz == lowHz ? 1u : 2u));                    // and no write without a reason
    refresh = 20u; round(kNever); round(kNever);                      // `dpu idle refresh 20` in the middle of it
    assert(panel / (reg & 0xffffu) == 20u);
    refresh = 10u; round(kNever);
    ++f; round(kNever);                                               // a new picture: the register is as before, the rate stays
    assert(reg == 0x80000001u && a.slow == 0u && panel == lowHz);
    for (uint32_t i = 0; i < 40u; ++i) round(kNever);
    assert(panel / (reg & 0xffffu) == 10u);
    round(3u);                                                        // input: both back
    assert(reg == 0x80000001u && panel == userHz);
}

int main() {
    assert(slowAutoref(144, 10) == (kAutorefEnable | 14u));
    assert(slowAutoref(60, 10) == (kAutorefEnable | 6u));
    assert(slowAutoref(60, 0) == (kAutorefEnable | 1u) && slowAutoref(0, 10) == (kAutorefEnable | 1u));
    assert(slowAutoref(60, 144) == (kAutorefEnable | 1u));
    for (const uint32_t hz : {144u, 120u, 90u, 60u}) stillPicture(hz, 60u);
    Autoref idle{};
    assert(autorefStep(idle, true, 0u, 60u, 10u) == 0u && idle.slow == 0u);        // the autorefresh is off: stays off
    assert(autorefStep(idle, false, 0u, 60u, 10u) == 0u);
    assert(autorefStep(idle, true, 0x80000001u, 60u, 0u) == 0u && idle.slow == 0u);
    assert(!stale(1099u, 1000u) && stale(1100u, 1000u) && !stale(5u, 0xfffffff0u) && stale(200u, 0xfffffff0u));

    // Still picture, no input: slow refresh first, then the low rate.
    State s{}; Want w{}; uint32_t t = 1000u, f = 7u;
    uint32_t slowAt = 0u, lowAt = 0u;
    for (uint32_t i = 0; i < 200u; ++i, t += 12u) {
        w = step(s, t, f, kNever, false);
        if (w.slowRefresh && !slowAt) slowAt = t - 1000u;
        if (w.lowRate && !lowAt) lowAt = t - 1000u;
    }
    assert(slowAt >= kSlowAfterMs && slowAt < kSlowAfterMs + 24u);
    assert(lowAt >= kLowRateAfterMs && lowAt < kLowRateAfterMs + 24u);

    // One flip (clock, blinking cursor) ends slow refresh but keeps the low rate.
    ++f; w = step(s, t, f, kNever, false); assert(!w.slowRefresh && w.lowRate);
    for (uint32_t i = 0; i < 40u; ++i) { t += 12u; if (i % 42u == 0u) ++f; w = step(s, t, f, kNever, false); assert(w.lowRate); }

    // A touch restores everything on the next tick.
    t += 12u; w = step(s, t, f, 5u, false); assert(!w.slowRefresh && !w.lowRate);
    // ... and stays off until the full quiet time has passed since the input.
    for (uint32_t ago = 5u; ago < kLowRateAfterMs; ago += 12u) { t += 12u; w = step(s, t, f, ago, false); assert(!w.lowRate); }

    // An animation without input (video, spinner) restores the rate within a few frames and holds it.
    for (uint32_t i = 0; i < 300u; ++i) { t += 12u; w = step(s, t, f, kNever, false); }
    assert(w.lowRate);
    uint32_t start = t;
    for (uint32_t i = 0; i < 100u; ++i) {
        t += 12u; f += 1u; w = step(s, t, f, kNever, false);
        if (t - start >= kWindowMs + 48u) assert(!w.lowRate && !w.slowRefresh);
    }

    // Screen off: never touch the hardware; no immediate low rate after waking.
    for (uint32_t i = 0; i < 400u; ++i) { t += 12u; w = step(s, t, f, kNever, true); assert(!w.slowRefresh && !w.lowRate); }
    t += 12u; w = step(s, t, f, kNever, false); assert(!w.lowRate);

    // 32-bit millisecond wrap.
    State v{}; uint32_t n = 0xffffff00u;
    for (uint32_t i = 0; i < 300u; ++i, n += 12u) w = step(v, n, 1u, kNever, false);
    assert(w.lowRate && w.slowRefresh);

    // ProMotion preset resolution and strict System Settings ceiling enforcement.
    ProMotionConfig cfg{};
    assert(resolveProMotionMode(kProMotionOff, &cfg) && cfg.idleRateHz == 0u && cfg.idleRefreshHz == 0u && cfg.idlePaceFps == 0u && cfg.idlePaceAfterMs == 0u);
    assert(resolveProMotionMode(kProMotionBalanced, &cfg) && cfg.idleRateHz == 60u && cfg.idleRefreshHz == 10u && cfg.idlePaceFps == 30u && cfg.idlePaceAfterMs == 3000u);
    assert(resolveProMotionMode(kProMotionSaver, &cfg) && cfg.idleRateHz == 60u && cfg.idleRefreshHz == 5u && cfg.idlePaceFps == 30u && cfg.idlePaceAfterMs == 800u);
    assert(resolveProMotionMode(kProMotionReading, &cfg) && cfg.idleRateHz == 60u && cfg.idleRefreshHz == 2u && cfg.idlePaceFps == 24u && cfg.idlePaceAfterMs == 800u);
    assert(!resolveProMotionMode(4u, &cfg));
    assert(!resolveProMotionMode(0xffffffffu, &cfg));
    assert(!resolveProMotionMode(kProMotionBalanced, nullptr));

    // Exact independent arithmetic for idlePaceDelayNs across all 4 panel ceilings (60/90/120/144 Hz).
    assert(idlePaceDelayNs(0u, 60u, 60u, false) == 0u);
    assert(idlePaceDelayNs(14u, 60u, 60u, false) == 0u);   // below 15 fps minimum
    assert(idlePaceDelayNs(15u, 60u, 60u, false) == (1000000000u / 15u) - (500000000u / 60u));
    assert(idlePaceDelayNs(60u, 60u, 60u, false) == 0u);   // never pace at/above ceiling
    assert(idlePaceDelayNs(90u, 60u, 60u, false) == 0u);
    assert(idlePaceDelayNs(30u, 60u, 60u, false) == (1000000000u / 30u) - (500000000u / 60u));    // 25,000,000 ns
    assert(idlePaceDelayNs(30u, 90u, 60u, false) == (1000000000u / 30u) - (500000000u / 60u));    // panel at 60 Hz idle TE
    assert(idlePaceDelayNs(30u, 120u, 120u, false) == (1000000000u / 30u) - (500000000u / 120u)); // panel at 120 Hz TE
    assert(idlePaceDelayNs(30u, 144u, 144u, false) == (1000000000u / 30u) - (500000000u / 144u)); // panel at 144 Hz TE
    assert(idlePaceDelayNs(24u, 60u, 60u, false) == (1000000000u / 24u) - (500000000u / 60u));
    assert(idlePaceDelayNs(30u, 0u, 0u, false) == (1000000000u / 30u) - (500000000u / 120u));     // userHz=0 fallback -> 120 Hz
    // Video playback floor = 60 fps across all 4 ceilings:
    assert(idlePaceDelayNs(30u, 60u, 60u, true) == 0u);    // 60 Hz ceiling -> pacing disabled
    assert(idlePaceDelayNs(24u, 60u, 60u, true) == 0u);
    assert(idlePaceDelayNs(24u, 90u, 90u, true) == (1000000000u / 60u) - (500000000u / 90u));
    assert(idlePaceDelayNs(30u, 120u, 120u, true) == (1000000000u / 60u) - (500000000u / 120u));
    assert(idlePaceDelayNs(24u, 144u, 144u, true) == (1000000000u / 60u) - (500000000u / 144u));
    assert(idlePaceDelayNs(60u, 120u, 120u, true) == (1000000000u / 60u) - (500000000u / 120u));

    // Stateful Controller lifecycle: boot default preservation, disable barrier, state reset on 0->1/2/3, workerTargetHz != 0.
    Controller bootOff{};
    initController(bootOff, false); // opd-dispidle=0
    assert(bootOff.mode == kProMotionOff && bootOff.idleRateHz == 0u && bootOff.idleRefreshHz == 0u);
    ApplyResult rBoot = applyPreset(bootOff, kProMotionBootDefault);
    assert(rBoot.ok && bootOff.mode == kProMotionOff && bootOff.idleRateHz == 0u); // opd-tuned stock never clobbers opd-dispidle=0

    Controller c{};
    initController(c, true); // opd-dispidle=1
    assert(c.mode == kProMotionBalanced && c.idleRateHz == 60u && c.idleRefreshHz == 10u && c.idlePaceFps == 30u && c.idlePaceAfterMs == 3000u);
    uint32_t ct = 1000u;
    uint32_t curHz = 120u;
    for (uint32_t i = 0; i < 160u; ++i, ct += 12u) {
        TickAction a = tickController(c, ct, 1u, kNever, false, 120u, curHz, false);
        if (a.launchFpsWorker) curHz = workerTargetHz(c, 120u);
    }
    assert(c.idleLow == 1u && curHz == 60u && workerTargetHz(c, 120u) == 60u);

    // Disable while low=1: clears idleLow immediately, launches worker, and workerTargetHz restores 120 Hz (never 0).
    ApplyResult rOff = applyPreset(c, kProMotionOff);
    assert(rOff.ok && rOff.clearAutoref && rOff.launchFpsWorker && c.idleLow == 0u);
    assert(workerTargetHz(c, 120u) == 120u);
    curHz = workerTargetHz(c, 120u);
    assert(curHz == 120u);
    // Subsequent tick in mode 0 must stay inactive and never re-set idleLow.
    TickAction aOff = tickController(c, ct + 12u, 1u, kNever, false, 120u, curHz, false);
    assert(!aOff.active && !aOff.wantSlowAutoref && !aOff.launchFpsWorker && c.idleLow == 0u);

    // Re-enable 0 -> 2 (Saver): idleState was reset, so tick 1 must NOT immediately enter slow/low.
    ApplyResult rSaver = applyPreset(c, kProMotionSaver);
    assert(rSaver.ok && !rSaver.clearAutoref && c.mode == kProMotionSaver && c.idleRefreshHz == 5u && c.idlePaceFps == 30u && c.idlePaceAfterMs == 800u);
    TickAction aFirst = tickController(c, ct + 5000u, 1u, kNever, false, 120u, 120u, false);
    assert(aFirst.active && !aFirst.wantSlowAutoref && c.idleLow == 0u);

    // Boot-default restore from Saver returns Balanced (since bootDispIdle=true).
    ApplyResult rRestore = applyPreset(c, kProMotionBootDefault);
    assert(rRestore.ok && c.mode == kProMotionBalanced && c.idleRefreshHz == 10u && c.idlePaceFps == 30u && c.idlePaceAfterMs == 3000u);
    assert(!applyPreset(c, 5u).ok);

    // inferProMotionMode distinguishes Balanced (refresh=10, pace=30) vs Saver (refresh=5, pace=30) cleanly.
    assert(inferProMotionMode(0u, 0u, 0u, kProMotionBalanced) == kProMotionOff);
    assert(inferProMotionMode(60u, 10u, 30u, kProMotionOff) == kProMotionBalanced);
    assert(inferProMotionMode(60u, 5u, 30u, kProMotionOff) == kProMotionSaver);
    assert(inferProMotionMode(60u, 2u, 24u, kProMotionOff) == kProMotionReading);
    assert(inferProMotionMode(90u, 15u, 0u, kProMotionBalanced) == kProMotionBalanced);

    // Tear-free pack/unpack mirror contract.
    {
        const uint64_t p0 = packIdlePace(0u, 0u);
        assert(unpackIdlePaceFps(p0) == 0u && unpackIdlePaceAfterMs(p0) == 0u);
        const uint64_t pBal = packIdlePace(30u, kPaceAfterBalancedMs);
        assert(unpackIdlePaceFps(pBal) == 30u && unpackIdlePaceAfterMs(pBal) == 3000u);
        const uint64_t pSav = packIdlePace(30u, kPaceAfterDefaultMs);
        assert(unpackIdlePaceFps(pSav) == 30u && unpackIdlePaceAfterMs(pSav) == 800u);
    }

    // syncIdlePace round-trip preserves Balanced 3000 ms quiet window (OPEN-3 regression).
    {
        Controller cs{};
        initController(cs, true);
        assert(cs.mode == kProMotionBalanced && cs.idlePaceFps == 30u && cs.idlePaceAfterMs == 3000u);
        syncIdlePace(cs, 0u);
        assert(cs.idlePaceFps == 0u && cs.idlePaceAfterMs == 0u);
        syncIdlePace(cs, 30u);
        assert(cs.mode == kProMotionBalanced && cs.idlePaceFps == 30u && cs.idlePaceAfterMs == 3000u);
        applyPreset(cs, kProMotionSaver);
        syncIdlePace(cs, 30u);
        assert(cs.mode == kProMotionSaver && cs.idlePaceFps == 30u && cs.idlePaceAfterMs == 800u);
    }

    // computeIdlePaceNs: time-advance triad, afterMs==0 off, media 60fps floor, powerFree bypass, concurrent input guard.
    {
        const uint64_t ms = 1000000ULL;
        const uint32_t expected30 = idlePaceDelayNs(30u, 120u, 120u, false);
        const uint32_t expected60 = idlePaceDelayNs(30u, 120u, 120u, true);
        assert(expected30 > 0u && expected60 > 0u && expected60 < expected30);
        // afterMs == 0 means disabled (D2 contract).
        assert(computeIdlePaceNs(30u, 0u, 120u, 120u, 10000ULL * ms, 0ULL, 0ULL, false, false) == 0u);
        // Power Free mode bypasses pacing even when completely untouched (OPEN-1).
        assert(computeIdlePaceNs(30u, 3000u, 120u, 120u, 10000ULL * ms, 1000ULL * ms, 0ULL, false, true) == 0u);
        // Time-advance triad on touch input (last touch at t=5000ms, window=3000ms):
        assert(computeIdlePaceNs(30u, 3000u, 120u, 120u, 4999ULL * ms, 5000ULL * ms, 0ULL, false, false) == 0u); // concurrent future input
        assert(computeIdlePaceNs(30u, 3000u, 120u, 120u, 7999ULL * ms, 5000ULL * ms, 0ULL, false, false) == 0u); // 2999ms < 3000ms -> active
        assert(computeIdlePaceNs(30u, 3000u, 120u, 120u, 8000ULL * ms, 5000ULL * ms, 0ULL, false, false) == expected30); // exact 3000ms -> paced
        assert(computeIdlePaceNs(30u, 3000u, 120u, 120u, 20000ULL * ms, 5000ULL * ms, 0ULL, false, false) == expected30); // post-burst quiet -> paced
        // External HID input (USB/BT mouse/trackpad) wakes immediately even while touch is stale:
        assert(computeIdlePaceNs(30u, 3000u, 120u, 120u, 20000ULL * ms, 5000ULL * ms, 19500ULL * ms, false, false) == 0u);
        // Active audio/video playback raises quiet floor to 60 fps:
        assert(computeIdlePaceNs(30u, 3000u, 120u, 120u, 20000ULL * ms, 5000ULL * ms, 0ULL, true, false) == expected60);
        // Non-zero sub-minimum afterMs clamps to 200 ms; excessive afterMs clamps to 60000 ms:
        assert(computeIdlePaceNs(30u, 50u, 120u, 120u, 5199ULL * ms, 5000ULL * ms, 0ULL, false, false) == 0u);
        assert(computeIdlePaceNs(30u, 50u, 120u, 120u, 5200ULL * ms, 5000ULL * ms, 0ULL, false, false) == expected30);
        assert(computeIdlePaceNs(30u, 120000u, 120u, 120u, 64999ULL * ms, 5000ULL * ms, 0ULL, false, false) == 0u);
        assert(computeIdlePaceNs(30u, 120000u, 120u, 120u, 65000ULL * ms, 5000ULL * ms, 0ULL, false, false) == expected30);
    }

    // setIdleRefresh / setIdleRate resync idlePaceAfterMs across Balanced <-> Saver transitions (OPEN-3).
    {
        Controller cr{};
        initController(cr, true);
        assert(cr.mode == kProMotionBalanced && cr.idleRefreshHz == 10u && cr.idlePaceAfterMs == 3000u);
        setIdleRefresh(cr, 5u);
        assert(cr.mode == kProMotionSaver && cr.idleRefreshHz == 5u && cr.idlePaceAfterMs == 800u);
        setIdleRefresh(cr, 10u);
        assert(cr.mode == kProMotionBalanced && cr.idleRefreshHz == 10u && cr.idlePaceAfterMs == 3000u);
        cr.idleLow = 1u;
        assert(setIdleRate(cr, 0u) && cr.idleLow == 0u);
    }

    std::puts("disp_idle_host_test: OK");
}
