// SPDX-License-Identifier: BSD-2-Clause-Patent
// The video core's clock levels (Opd2515VideoScale.h)
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include "../board/opd2515/package/Opd2515VideoProto.h"
#include "../board/opd2515/package/Opd2515VideoScale.h"
#include "../board/opd2515/package/qcom_iris/kernel/IrisBusy.h"
using namespace opd2515_video;

static void testCorners() {
    for (uint32_t i = 0; i < kCornerCount; ++i) {
        const Corner &c = kCorners[i];
        const double core = 19.2 * (c.coreL + c.coreAlpha / 65536.0), ctl = 19.2 * (c.ctlL + c.ctlAlpha / 65536.0),
                     b = 19.2 * (c.bL + c.bAlpha / 65536.0);
        assert(core > 2.0 * c.coreMhz - 0.1 && core < 2.0 * c.coreMhz + 0.1);
        assert(ctl > c.ctlMhz - 0.1 && ctl < c.ctlMhz + 0.1);
        assert(b > 2.0 * c.bMhz - 0.1 && b < 2.0 * c.bMhz + 0.1);
        if (i) assert(c.coreMhz > kCorners[i - 1].coreMhz && c.level > kCorners[i - 1].level);
    }
    // The rail for a rate: rate_max of the three clocks in videocc-canoe.c with the changes of video_cc_canoe_fixup_alor, and the RPMh levels behind
    // the names. 0: no rate of its own there.
    static constexpr uint32_t kLevels[] = {56, 64, 128, 192, 256, 384, 400, 416};
    static constexpr uint32_t kCore[] = {240, 338, 420, 444, 560, 630, 800, 970}, kB[] = {240, 338, 420, 444, 533, 630, 0, 800},
                              kCtl[] = {360, 507, 630, 666, 800, 1104, 1260, 1260};
    const auto needs = [](const uint32_t *most, uint32_t mhz) { uint32_t i = 0; while (most[i] < mhz) ++i; return kLevels[i]; };
    for (const Corner &c : kCorners) {
        const uint32_t core = needs(kCore, c.coreMhz), b = needs(kB, c.bMhz), ctl = needs(kCtl, c.ctlMhz);
        assert(c.level == core && c.level >= b && c.level >= ctl);
    }
    static_assert(kPllCfgCtlU == 0x0a8060e0u);                         // config_ctl_hi_val there
    static_assert(kPauseLooks * kScaleTickMs == 4000u);
}

// The way between two levels, with every PLL (for good, or once) and every vote failing in turn. The clock never runs above its supply.
struct Chip {
    uint32_t rail, pll[3];        // the level RPMh has, the level whose rate each PLL has
    uint32_t votes = 0u;
    uint64_t lost = 0u;           // a bit for each vote: no answer; `taken`: it has it all the same
    bool     taken = false;
    uint32_t dead = 3u;           // this PLL does not follow
    bool     once = false;        // the first time only
    bool     bad = false;
    explicit Chip(uint32_t at) : rail(kCorners[at].level), pll{at, at, at} {}
    void look() { for (uint32_t p : pll) if (kCorners[p].level > rail) bad = true; }
    void go(Mover &m, uint32_t to) {
        m.go(to, [this](uint32_t level) {
            const bool no = votes < 64u && (lost >> votes & 1u) != 0u;
            ++votes;
            if (!no || taken) rail = level;
            look();
            return no ? -60 : 0;
        }, [this](uint32_t which, uint32_t l, uint32_t alpha) {
            if (which == dead) { if (once) dead = 3u; return false; }
            for (uint32_t i = 0; i < kCornerCount; ++i) {
                const Corner &c = kCorners[i];
                const uint32_t want[] = {c.ctlL, c.ctlAlpha, c.coreL, c.coreAlpha, c.bL, c.bAlpha};
                if (want[2u * which] == l && want[2u * which + 1u] == alpha) { pll[which] = i; break; }   // the lowest level with this rate
            }
            look();
            return true;
        });
        look();
    }
};
static void testMover() {
    for (uint32_t from = 0; from < kCornerCount; ++from) for (uint32_t to = 0; to < kCornerCount; ++to) for (uint32_t dead = 0; dead < 4u; ++dead)
    for (uint64_t lost = 0; lost < 16u; ++lost) for (bool taken : {false, true}) for (bool once : {false, true}) {
        Mover m = {};
        m.started();
        Chip c(kStartCorner);
        c.go(m, from);
        assert(m.at == from && !c.bad && c.rail == kCorners[from].level && m.fails == 0u);
        c.dead = dead; c.once = once; c.votes = 0u; c.lost = lost; c.taken = taken;
        c.go(m, to);
        assert(!c.bad);
        const bool raiseLost = to > from && (lost & 1u) != 0u;
        if (to == from) { assert(c.votes == 0u && m.at == from); continue; }
        if (raiseLost) {
            assert(m.at == from && !m.broken && m.fails == 1u && m.pause == kPauseLooks);
            for (uint32_t k = 1u; k < kPauseLooks; ++k) c.go(m, to);
            assert(m.at == from && c.votes == 2u);                              // no vote after vote
        } else if (dead > 2u) {
            assert(m.at == to && m.switches == (from != kStartCorner) + 1u && !m.broken);
            assert(c.pll[1] == to && kCorners[c.pll[0]].ctlMhz == kCorners[to].ctlMhz && kCorners[c.pll[2]].bMhz == kCorners[to].bMhz);
            if (lost == 0u) assert(c.rail == kCorners[to].level);
        } else {
            assert(m.broken && m.fails == 1u);
            for (uint32_t i = 0; m.at == kStartCorner && i < 3u; ++i) assert((i == dead && !once) || c.pll[i] == kStartCorner);
            if (once && lost == 0u) assert(m.at == kStartCorner && c.rail == kCorners[kStartCorner].level);
        }
        // The fault is over: a broken one ends at the starting level whatever is asked for, the others where they are sent
        const bool broken = m.broken;
        c.lost = 0u;
        c.dead = 3u;
        for (uint32_t k = 0; k < kPauseLooks + 1u; ++k) c.go(m, to);
        assert(!c.bad && m.at == (broken ? kStartCorner : to) && c.rail >= kCorners[m.at].level);
        m.pause = 5u;
        m.started();
        assert(m.at == kStartCorner && m.pause == 0u && m.broken == broken);
    }
}

static void testBusy() {
    iris::Busy b;
    b.set(false, 100);
    assert(b.total(200) == 0u);
    b.set(true, 1000);
    b.set(true, 1500);                                  // said again: it goes on
    assert(b.total(1700) == 700u && b.total(900) == 0u);
    b.set(false, 2000);
    b.set(false, 2500);
    assert(b.total(9000) == 1000u);
    b.set(true, 10000);
    b.set(false, 10030);
    assert(b.total(20000) == 1030u);
}

// alor_clk_table and rate_max of OPPO's driver, for the levels above the starting one; whatever the load, it leads no further.
static void testAbove4k() {
    static_assert(kCornerCount == 8u && kTopCorner == 7u && kStartCorner == 4u);
    const Corner &turbo = kCorners[5], &most = kCorners[6], &last = kCorners[7];
    assert(turbo.coreMhz == 630u && turbo.bMhz == 630u && turbo.ctlMhz == 1104u && turbo.level == 384u);   // RPMH_REGULATOR_LEVEL_TURBO
    assert(most.coreMhz == 800u && most.bMhz == 630u && most.ctlMhz == 1260u && most.level == 400u);       // RPMH_REGULATOR_LEVEL_TURBO_L0
    assert(last.coreMhz == 970u && last.bMhz == 800u && last.ctlMhz == 1260u && last.level == 416u);       // RPMH_REGULATOR_LEVEL_TURBO_L1
    static_assert(kPllLatch == 0x4000u && kPllLatched == 0x2000u);   // LUCID_5LPE_PLL_LATCH_INPUT and _ACK_LATCH of Linux's clk-alpha-pll.c
    for (uint32_t now = 0; now < kCornerCount; ++now) {
        ScaleState s = {};
        uint64_t cycles = 0;
        for (uint32_t t = 0; t < 3000u; t += kScaleTickMs, cycles += 1000000000ull) assert(scaleStep(s, t, cycles, 0, t * 1000ull, now) <= kTopCorner);
    }
}

// One look after another by hand: at `now`, `mhz` of work a second in the time since the last one
static void testLimits() {
    const auto look = [](ScaleState &s, uint32_t &t, uint64_t &cycles, uint64_t &busyUs, uint32_t mhz, uint32_t now, uint32_t ms = kScaleTickMs) {
        t += ms;
        cycles += static_cast<uint64_t>(mhz) * 1000u * ms;
        busyUs += static_cast<uint64_t>(mhz) * 1000u * ms / kCorners[now].coreMhz;
        return scaleStep(s, t, cycles, 0u, busyUs, now);
    };
    const auto fresh = [](ScaleState &s, uint32_t now) { s = {}; (void)scaleStep(s, 0u, 0u, 0u, 0u, now); };
    ScaleState s;
    uint32_t t = 0u;
    uint64_t cycles = 0u, busyUs = 0u;
    fresh(s, 3u);
    assert(look(s, t, cycles, busyUs, 444u * 69u / 100u, 3u) == 3u);                      // up to 70 % of the level: it stays
    fresh(s, 3u); t = 0u; cycles = busyUs = 0u;
    assert(look(s, t, cycles, busyUs, 444u * 72u / 100u, 3u) == 4u);                      // more: the next one
    fresh(s, 1u); t = 0u; cycles = busyUs = 0u;
    assert(look(s, t, cycles, busyUs, 338u * 84u / 100u, 1u) == 2u);                      // 284 MHz: level 2 is enough
    fresh(s, 1u); t = 0u; cycles = busyUs = 0u;
    assert(look(s, t, cycles, busyUs, 338u * 87u / 100u, 1u) == kStartCorner);            // full: how much more is not known
    for (uint32_t now = kStartCorner; now < kTopCorner; ++now) {
        fresh(s, now); t = 0u; cycles = busyUs = 0u;
        const uint32_t to = look(s, t, cycles, busyUs, kCorners[now].coreMhz, now);
        assert(to > now && kCorners[to].coreMhz * kLoadPercent / 100u >= (to < kTopCorner ? kCorners[now].coreMhz : 0u));
    }
    fresh(s, 6u); t = 0u; cycles = busyUs = 0u;                                           // down after a second, no earlier
    for (uint32_t k = 0; k < 4u; ++k) assert(look(s, t, cycles, busyUs, 100u, 6u) == 6u);
    assert(look(s, t, cycles, busyUs, 100u, 6u) == 0u);
    fresh(s, 6u); t = 0u; cycles = busyUs = 0u;                                           // and only if it was less all the time
    for (uint32_t k = 0; k < 12u; ++k) assert(look(s, t, cycles, busyUs, k % 3u == 2u ? 500u : 100u, 6u) == 6u);
    // Many bits in small pictures: 100 Mbit/s need 500 MHz, whatever the blocks say
    s = {};
    (void)scaleStep(s, 0u, 0u, 0u, 0u, 4u);
    assert(scaleStep(s, 250u, 0u, 100u * 1000u * 250u, 250000u, 4u) == 6u && s.needMhz == 500u);
    static_assert(workCycles(8160u, 0u, 1u) == 8160u * 218u + 50000u && workCycles(0u, 8160u, 2u) == 8160u * 300u + 100000u);
}

static uint64_t frameCycles(uint32_t w, uint32_t h, bool encoder) {
    const uint64_t blocks = static_cast<uint64_t>((w + 15u) / 16u) * ((h + 15u) / 16u);
    return workCycles(encoder ? 0u : blocks, encoder ? blocks : 0u, 1u);
}

// What the core really needs a block: measured on the tablet at 240 to 970 MHz, HEVC 96 to 121 (Opd2515VideoScale.h).
// For encoding a round number above the 138 that an export of 4K at 533 MHz came to (119 pictures a second, 2026-12-28).
constexpr uint32_t kRealDecode = 110u, kRealEncode = 160u;

struct Film { uint32_t w, h, fps, mbit; bool encoder; };
struct Core {
    ScaleState s = {};
    uint32_t t = 1000u, now = kStartCorner;
    uint64_t cycles = 5, bits = 7, busyUs = 11;
};
// Plays `fps` pictures a second for `ms`; a core slower than that finishes only what it can. `starved`: an input lies inside all the time.
static uint32_t play(Core &c, const Film &f, uint32_t ms, bool starved = false) {
    const uint64_t blocks = static_cast<uint64_t>((f.w + 15u) / 16u) * ((f.h + 15u) / 16u);
    for (const uint32_t end = c.t + ms; c.t < end;) {
        c.t += kScaleTickMs;
        const uint64_t room = static_cast<uint64_t>(kCorners[c.now].coreMhz) * 1000u * kScaleTickMs, cost = blocks * (f.encoder ? kRealEncode : kRealDecode);
        double pictures = f.fps * kScaleTickMs / 1000.0;
        if (pictures * static_cast<double>(cost) > static_cast<double>(room)) pictures = static_cast<double>(room) / static_cast<double>(cost);
        c.cycles += static_cast<uint64_t>(pictures * static_cast<double>(frameCycles(f.w, f.h, f.encoder)));
        c.bits += static_cast<uint64_t>(f.mbit) * 1000u * kScaleTickMs;
        c.busyUs += starved ? kScaleTickMs * 1000u : static_cast<uint64_t>(pictures * static_cast<double>(cost) / kCorners[c.now].coreMhz);
        c.now = scaleStep(c.s, c.t, c.cycles, c.bits, c.busyUs, c.now);
    }
    return c.now;
}

static void testScale() {
    struct { Film f; uint32_t corner; } const films[] = {
        {{1280, 720, 30, 5, false}, 0}, {{1920, 1080, 60, 20, false}, 0}, {{3840, 2160, 30, 40, false}, 0}, {{3840, 2160, 60, 60, false}, 1},
        {{3840, 2160, 120, 90, false}, 5}, {{7680, 4320, 30, 100, false}, 5}, {{7680, 4320, 60, 200, false}, 7}, {{1280, 720, 30, 4, true}, 0}};
    const Film copy = {3840, 2160, 5000, 0, false};   // as fast as it goes
    for (const auto &film : films) {
        Core c;
        c.t = 0xfff00000u;
        (void)scaleStep(c.s, c.t, c.cycles, c.bits, c.busyUs, c.now);
        assert(play(c, film.f, 1000u) >= kStartCorner);                                // the first second at the starting level or above
        const uint32_t got = play(c, film.f, 6000u);
        if (got != film.corner) std::printf("%ux%u@%u: %u, not %u (need %u)\n", film.f.w, film.f.h, film.f.fps, got, film.corner, c.s.needMhz);
        assert(got == film.corner);
        assert(play(c, film.f, 20000u) == film.corner);                                // and it stays there
        assert(play(c, copy, kScaleTickMs) >= kStartCorner);                           // an export: the starting level at once, then up
        assert(play(c, copy, 3u * kScaleTickMs) == kTopCorner);
        assert(play(c, copy, 5000u) == kTopCorner);
        assert(play(c, {1280, 720, 30, 5, false}, 6000u) == 0u);                       // and down again behind it
    }
    // An input inside all the time (a player that decodes ahead and then waits): never more than what the pictures can have cost.
    Core c;
    (void)scaleStep(c.s, c.t, c.cycles, c.bits, c.busyUs, c.now);
    assert(play(c, {1920, 1080, 30, 10, false}, 5000u, true) == 0u);
    assert(scaleStep(c.s, c.t + 1u, c.cycles, c.bits, c.busyUs, 3u) == 3u);            // too soon: nothing changes
    static_assert(cornerFor(2000u) == kTopCorner && cornerFor(970u) == 7u && cornerFor(969u) == 6u && cornerFor(533u) == 4u &&
                  cornerFor(240u) == 0u && cornerFor(100u) == 0u);
}

int main() {
    testCorners(); testMover(); testBusy(); testAbove4k(); testLimits(); testScale();
    std::puts("video_scale_host_test: OK");
}
