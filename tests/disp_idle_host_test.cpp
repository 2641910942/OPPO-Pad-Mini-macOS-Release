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

// A panel that takes a new picture with each of its frames, a film (thousandths of a picture a second), the video decoder, which makes its pictures
// `burst` at a time, something else that moves, and a decoder whose pictures nobody sees (behind). Of a thousand pictures of the film `lost` do not
// come in time, whichever they are. The driver looks every 12 ms, and the panel runs at 60 Hz or 120 Hz as it wants.
struct Tablet {
    uint32_t film = 0, other = 0, behind = 0, burst = 1, lost = 0, dice = 1, films = kFilms30;
    bool decoder = true, off = false;
    uint32_t sinceInput = kNever, panel = 120u, switches = 0u, lowMs = 0u, still = 0u;
    State s{};
    uint32_t ms = 0xffffff00u, flips = 0xfffffff0u, decoded = 0xffffffc0u;   // all three pass zero on the way
    uint64_t sinceTe = 0u, filmDue = 0u, otherDue = 0u, decoderDue = 0u, behindDue = 0u;   // microseconds; billionths of a picture

    static bool due(uint64_t &a, uint64_t add, uint64_t one) { a += add; const bool y = a >= one; a %= one; return y; }
    void run(uint32_t forMs) {
        constexpr uint64_t kOne = 1000000000u;
        for (uint32_t end = forMs / 12u; end != 0u; --end) {
            ms += 12u;
            if (sinceInput != kNever) sinceInput += 12u;
            const uint32_t te = 1000000u / panel, before = flips;
            for (sinceTe += 12000u; sinceTe >= te; sinceTe -= te) {
                bool f = due(filmDue, uint64_t{film} * te, kOne);
                if (f) { dice = dice * 1103515245u + 12345u; f = (dice >> 16) % 1000u >= lost; }
                const bool o = due(otherDue, uint64_t{other} * te, kOne);
                if (f || o) ++flips;
            }
            if (decoder) for (decoderDue += uint64_t{film} * 12000u; decoderDue >= kOne * burst; decoderDue -= kOne * burst) decoded += burst;
            for (behindDue += uint64_t{behind} * 12000u; behindDue >= kOne; behindDue -= kOne) ++decoded;
            const Want w = step(s, ms, flips, sinceInput, off, films, decoded);
            if (flips != before) still = 0u; else still += 12u;
            assert(!w.slowRefresh || still >= kSlowAfterMs - 12u);
            const uint32_t want = w.lowRate ? 60u : 120u;
            if (want != panel) { panel = want; ++switches; }
            if (panel == 60u) lowMs += 12u;
        }
    }
    uint32_t until(uint32_t hz, uint32_t mostMs) { uint32_t n = 0u; while (panel != hz && n < mostMs) { run(12u); n += 12u; } return n; }
    void touch() { sinceInput = 0u; }
};

static void films() {
    // 60 Hz is for a film of 30 (and the 29.97 of television): each picture for two frames of the panel. One of 60 (59.94) only when asked for.
    for (const uint32_t films : {0u, kFilms30, kFilms60})
        for (const uint32_t rate : {23976u, 24000u, 25000u, 26000u, 27000u, 29970u, 30000u, 33000u, 34000u, 36000u, 40000u, 45000u, 48000u, 50000u, 54000u, 59940u, 60000u,
                                    66000u, 72000u, 90000u, 120000u}) {
            const uint32_t whole = (rate + 500u) / 1000u;
            const bool taken = (whole == 30u && films != 0u) || (whole == 60u && films == kFilms60);
            Tablet t; t.film = rate; t.films = films;
            t.run(4000u); assert(t.panel == 120u);                    // not in its first seconds
            t.run(4000u); assert((t.panel == 60u) == taken);
            t.run(592000u);                                           // ten minutes
            assert(taken ? t.lowMs >= 540000u : t.lowMs == 0u);
            assert(whole != 30u || t.switches == (taken ? 1u : 0u));
        }
    // Beside something small that moves (a spinner, a progress bar), 24, 25, 48 and 50 are more pictures a second, 30 or 60 perhaps, but still not even:
    // never, also not with a player that decodes a second ahead at some time.
    for (const uint32_t rate : {23976u, 24000u, 25000u, 48000u, 50000u}) for (uint32_t other = 1000u; other <= 30000u; other += 1000u)
        for (const uint32_t burst : {1u, 4u, 8u, 12u, 16u}) for (const uint32_t ahead : {0u, 10u, 30u}) for (const uint32_t at : {3000u, 3400u, 3800u}) {
            Tablet t; t.films = kFilms60; t.film = rate; t.other = other; t.burst = burst; t.filmDue = uint64_t{other} * 31000u;
            t.run(at); t.decoded += ahead;
            t.run(57000u); assert(t.lowMs == 0u);
        }
    // Players decode several pictures at once.
    for (const uint32_t burst : {4u, 8u, 15u}) {
        Tablet t; t.film = 30000u; t.burst = burst;
        t.run(600000u); assert(t.lowMs >= 570000u && t.switches <= 3u);
    }
    // The same rates without the video decoder: a game, a page that moves by itself, a screen that is recorded, a film that the CPU decodes.
    for (const uint32_t rate : {30000u, 60000u}) {
        Tablet t; t.film = rate; t.decoder = false; t.films = kFilms60;
        t.run(120000u); assert(t.lowMs == 0u);
        t.decoded += 5000u;                                           // a clip that was read as fast as it goes, and never shown
        t.run(120000u); assert(t.lowMs == 0u);
        for (const uint32_t behind : {rate / 2u, rate + rate / 4u, rate * 2u, 400000u}) {   // or one that is read all the time, an export
            t.behind = behind; t.run(120000u); assert(t.lowMs == 0u);
        }
    }
    {   // The clock in the menu bar beside a film is no reason to switch. Something that moves is, at once, also after a pause and when the film is over.
        Tablet t; t.film = 30000u; t.other = 1000u;
        for (uint32_t i = 0u; i < 20u; ++i) { t.run(30000u); t.otherDue = (t.otherDue + 370000000u) % 1000000000u; }
        assert(t.panel == 60u && t.switches == 1u);
        t.other = 60000u; assert(t.until(120u, 1000u) <= 240u);
        t.run(60000u); assert(t.panel == 120u && t.switches == 2u);
    }
    for (const uint32_t other : {60000u, 90000u, 120000u}) for (const uint32_t pause : {0u, 5000u}) for (uint32_t phase = 0u; phase < 1000u; phase += 48u) {
        Tablet t; t.film = 30000u;
        t.run(20000u + phase); assert(t.panel == 60u);
        if (pause != 0u) { t.film = 0u; t.run(pause); assert(t.panel == 60u && t.switches == 1u); }   // the picture stands still: the low rate stays
        t.other = other; assert(t.until(120u, 1000u) <= 240u);
    }
    for (const uint32_t other : {20000u, 24000u, 40000u}) {           // slower than that: within two seconds
        Tablet t; t.film = 30000u; t.run(20000u); assert(t.panel == 60u);
        t.other = other; assert(t.until(120u, 5000u) <= 2000u);
    }
    // Beside a film of 60 it cannot be seen at 60 Hz. The panel looks at the full rate again and again, and stays there when it finds it.
    for (const uint32_t begins : {8000u, 14000u, 26000u, 50000u, 100000u, 400000u}) {
        Tablet t; t.film = 60000u; t.films = kFilms60;
        t.run(begins); t.other = 120000u;
        t.run(82000u); assert(t.panel == 120u);
        const uint32_t before = t.switches;
        t.run(60000u); assert(t.panel == 120u && t.switches == before);
    }
    for (const uint32_t rate : {30000u, 60000u}) {                    // A finger: the full rate with the next look, for some seconds after the last touch.
        Tablet t; t.film = rate; t.films = kFilms60;
        assert(t.until(60u, 10000u) < 8000u);
        t.touch(); t.run(12u); assert(t.panel == 120u);
        t.run(5000u); assert(t.panel == 120u);
        t.run(3000u); assert(t.panel == 60u);
    }
    {   // Late pictures for a third of a second: forgiven.
        Tablet t; t.film = 30000u;
        t.run(10000u); assert(t.panel == 60u);
        t.film = 20000u; t.run(300u); t.film = 30000u; t.run(5000u); assert(t.panel == 60u && t.switches == 1u);
    }
    // A player that loses one picture of a hundred is known within half a minute. One that is not fast enough does not switch the panel to and fro all the
    // time: no more than ten times in ten minutes (a film of 60: with the looks at the full rate thirty).
    for (const uint32_t rate : {30000u, 60000u}) for (uint32_t lost = 0u; lost <= 130u; lost += 10u) {
        Tablet t; t.film = rate; t.lost = lost; t.films = kFilms60;
        t.run(30000u); assert(lost > 10u || rate != 30000u || t.lowMs != 0u);
        t.run(570000u); assert(t.switches <= (rate == 30000u ? 10u : 30u));
    }
    // Films that broke off make the panel wait longer, but not for the next one: nobody touches the tablet between two of a list.
    for (const uint32_t rate : {30000u, 60000u}) {
        Tablet t; t.film = rate; t.films = kFilms60;
        for (uint32_t n = 0u; n < 4u; ++n) { assert(t.until(60u, 60000u) < 60000u); t.other = 120000u; t.run(20000u); t.other = 0u; }
        if (rate == 30000u) assert(t.until(60u, 60000u) > 15000u);    // the same film: by now it has to be steady for long
        t.film = 0u; t.other = 120000u; t.run(12000u); t.other = 0u; assert(t.panel == 120u);
        t.film = rate; assert(t.until(60u, 60000u) < 9000u);          // another
    }
    // A film that has to load again and again, with something turning meanwhile, is the same film: the panel is not switched to and fro.
    for (const uint32_t rate : {30000u, 60000u}) for (const uint32_t gap : {2000u, 3000u, 5000u, 8000u}) {
        Tablet t; t.film = rate; t.films = kFilms60;
        for (uint32_t past = 0u; past < 600000u; past += 10000u + gap) { t.film = rate; t.other = 0u; t.run(10000u); t.film = 0u; t.other = 60000u; t.run(gap); }
        assert(rate != 30000u || t.switches <= 10u);
    }
    {   // The decoder's batches as the tablet showed them (int68, 2026-12-30: pictures decoded in each second of a film of 60 that lost none).
        static const uint32_t made[] = {60, 61, 59, 57, 60, 58, 69, 60, 57, 58, 57, 60, 64, 65, 59, 58, 59, 58, 63, 65, 60, 57, 59, 58, 67, 62, 59, 57, 57, 63, 65, 55, 58, 62,
                                        67, 58, 56, 59, 64, 61, 61, 60, 56, 59, 69, 61, 57, 56, 59, 70, 58, 57, 57};
        constexpr uint32_t kMade = sizeof made / sizeof made[0];
        for (uint32_t from = 0u; from < kMade; ++from) {              // whichever second the film is looked at first
            Film g; filmReset(g, 0u, 0u, 0u);
            uint32_t all = 0u, seen = 0u;
            for (uint32_t n = 0u; n < kMade; ++n) { all += made[(from + n) % kMade]; if (filmStep(g, (n + 1u) * 1000u, (n + 1u) * 60u, all, 15u, kFilms60)) ++seen; }
            assert(g.need == kFilmWindows && seen >= 38u);
        }
        Film f; filmReset(f, 0u, 0u, 0u);
        uint32_t decoded = 0u, ms = 0u, flips = 0u, low = 0u, broke = 0u;
        for (const uint32_t n : made) { decoded += n; ms += 1000u; flips += 60u; if (filmStep(f, ms, flips, decoded, 15u, kFilms60)) ++low; if (f.missed || f.rate == 0u) ++broke; }
        assert(broke == 0u && low >= 40u);
        // A film of 50 with something small beside it is 60 as well, but not a film of 60.
        filmReset(f, 0u, 0u, 0u); decoded = ms = flips = low = 0u;
        for (uint32_t n = 0u; n < 60u; ++n) { decoded += 50u; ms += 1000u; flips += 60u; if (filmStep(f, ms, flips, decoded, 15u, kFilms60)) ++low; }
        assert(low == 0u);
    }
    {   // The screen goes off and on; the switch is turned off while a film runs.
        Tablet t; t.film = 30000u;
        t.run(10000u); assert(t.panel == 60u); t.off = true; t.run(12u); assert(t.panel == 120u);
        t.run(5000u); t.off = false; t.run(4000u); assert(t.panel == 120u);
        t.run(4000u); assert(t.panel == 60u);
        t.films = 0u; t.run(240u); assert(t.panel == 120u);
        t.run(20000u); assert(t.panel == 120u);
    }
}

// The switch for films inside the controller: for films of 30 at the start, and a preset leaves it as it is.
static void filmSwitch() {
    const auto play = [](Controller &c, uint32_t user, uint32_t &ms, uint32_t &pictures) {   // twenty seconds of a film of 30, a look every 10 ms
        for (uint32_t i = 1u; i <= 2000u; ++i) {
            ms += 10u;
            if (i % 10u == 3u || i % 10u == 6u || i % 10u == 9u) ++pictures;
            (void)tickController(c, ms, pictures, kNever, false, user, c.idleLow != 0u ? 60u : user, false, pictures);
        }
        return c.idleLow;
    };
    for (const uint32_t mode : { kProMotionOff, kProMotionBalanced, kProMotionSaver, kProMotionReading }) for (const uint32_t films : { 0u, kFilms30 }) {
        Controller c{};
        uint32_t ms = 1000u, pictures = 0u;
        initController(c, true);
        assert(c.films == kFilms30);
        c.films = films;
        assert(applyPreset(c, mode).ok && c.films == films);
        assert(play(c, 120u, ms, pictures) == (films != 0u && mode != kProMotionOff ? 1u : 0u));
        c.films = 0u;                                        // switched off while the film plays: the next picture is an animation again
        assert(play(c, 120u, ms, pictures) == 0u);
        c.films = films;
        assert(play(c, 60u, ms, pictures) == 0u);            // the user has chosen 60 Hz: nothing to lower
    }
    Controller c{};
    uint32_t ms = 1000u, pictures = 0u;
    initController(c, true);
    c.films = kFilms30;
    c.idleRateHz = 90u;                                      // the rule was only made for a panel at 60
    assert(play(c, 120u, ms, pictures) == 0u);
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

    films();
    filmSwitch();

    // The way down breaks off after its first command: the panel runs at 60 already. The way back to 120 must be sent.
    {
        Controller c{};
        initController(c, true);
        c.idleLow = 1u;
        assert(workerTargetHz(c, 120u) == 60u);
        const uint32_t cur = panelHzAfterSwitch(120u, 60u, false, true);
        c.idleLow = 0u;
        assert(workerTargetHz(c, 120u) == 120u && cur != 120u);
        // The user picks 120 at 60 and it fails: nothing changes, so nobody sends the old 60 behind macOS' back.
        assert(panelHzAfterSwitch(60u, 120u, false, false) == 60u);
        assert(panelHzAfterSwitch(120u, 60u, true, true) == 60u && panelHzAfterSwitch(60u, 120u, true, false) == 120u);
    }
    std::puts("disp_idle_host_test: OK");
}
