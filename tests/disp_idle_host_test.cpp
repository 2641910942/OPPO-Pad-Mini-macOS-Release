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
    std::puts("disp_idle_host_test: OK");
}
