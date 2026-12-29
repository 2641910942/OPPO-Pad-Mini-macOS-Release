// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clock levels of the video core and the choice between them.
// Rates and rail levels: OPPO's published sources for this tablet (oppo/sm8845_b_16.0_pad_mini): msm_vidc_alor.c (alor_clk_table) and
// videocc-canoe.c (rate_max, fixup for alor). Cycles per macroblock: msm_vidc_clock_iris4.c (one pipe).
#pragma once
#include <stdint.h>

namespace opd2515_video {

struct Corner {
    uint32_t coreMhz, bMhz;      // mvs0 and mvs0b: PLL1 and PLL2, divided by 2
    uint32_t ctlMhz;             // mvs0c: PLL0
    uint32_t level;              // mmcx.lvl and mxc.lvl
    uint32_t coreL, coreAlpha;   // PLL1 from 19.2 MHz
    uint32_t bL, bAlpha;         // PLL2
    uint32_t ctlL, ctlAlpha;     // PLL0
};
constexpr Corner kCorners[] = {
    {240u, 240u,  360u,  56u, 25u, 0x0000u, 25u, 0x0000u, 18u, 0xc000u},
    {338u, 338u,  507u,  64u, 35u, 0x3555u, 35u, 0x3555u, 26u, 0x6800u},
    {420u, 420u,  630u, 128u, 43u, 0xc000u, 43u, 0xc000u, 32u, 0xd000u},
    {444u, 444u,  666u, 192u, 46u, 0x4000u, 46u, 0x4000u, 34u, 0xb000u},
    {533u, 533u,  800u, 256u, 55u, 0x8555u, 55u, 0x8555u, 41u, 0xaaabu},
    {630u, 630u, 1104u, 384u, 65u, 0xa000u, 65u, 0xa000u, 57u, 0x8000u},
    {800u, 630u, 1260u, 400u, 83u, 0x5555u, 65u, 0xa000u, 65u, 0xa000u},
    {970u, 800u, 1260u, 416u, 101u, 0x0aabu, 83u, 0x5555u, 65u, 0xa000u},
};
constexpr uint32_t kCornerCount = sizeof(kCorners) / sizeof(kCorners[0]);
// The level every start begins at, and the one to go back to when a clock does not follow: enough for 4K at 120 pictures a second.
constexpr uint32_t kStartCorner = 4u;
// The highest level load may ask for: OPPO's highest. Measured 2026-12-25, a picture of 7680x4320 HEVC: 12.9 ms, 23.3 ms at level 4.
constexpr uint32_t kTopCorner = kCornerCount - 1u;

// The highest level that is not above a wish in MHz (s6 tune video.clock).
constexpr uint32_t cornerFor(uint32_t mhz) {
    uint32_t c = kTopCorner;
    while (c && kCorners[c].coreMhz > mhz) --c;
    return c;
}

// How a running PLL of this family (Taycan EKO_T) takes a new rate: Linux gives it the operations of the Lucid Evo family, whose latch is
// bit 14 of the mode register and whose answer is bit 13. Bits 22 and 29 are the older Trion family's: here bit 29 always reads 1 and
// the rate stays what it was.
constexpr uint32_t kPllLatch = 1u << 14, kPllLatched = 1u << 13;

// The level the core is at, and the way to another: the supply first on the way up, last on the way down.
//   supply(level): asks for it, 0 = there. pll(which, l, alpha): gives PLL0..2 the rate, true = it has it.
constexpr uint32_t kPauseLooks = 16u;   // after a vote without an answer (it costs a tenth of a second): four seconds without a rise
struct Mover {
    uint32_t at, pause;                 // `at` counts from started() on
    bool     broken;                    // a clock did not follow: the starting level from now on, until the restart
    uint32_t switches, fails;

    void started() { at = kStartCorner; pause = 0u; }

    template <typename Pll>
    static bool clocks(const Corner &c, Pll pll) {   // all three, also behind one that does not follow
        const bool ctl = pll(0u, c.ctlL, c.ctlAlpha), core = pll(1u, c.coreL, c.coreAlpha), b = pll(2u, c.bL, c.bAlpha);
        return ctl && core && b;
    }

    template <typename Supply, typename Pll>
    void go(uint32_t to, Supply supply, Pll pll) {
        if (broken) to = kStartCorner;
        if (pause) --pause;
        if (to >= kCornerCount || to == at || (to > at && pause)) return;
        if (to > at && supply(kCorners[to].level) != 0) {
            ++fails;
            pause = kPauseLooks;
            (void)supply(kCorners[at].level);
            return;
        }
        if (clocks(kCorners[to], pll)) {
            if (to < at) (void)supply(kCorners[to].level);
            at = to;
            ++switches;
            return;
        }
        // Some have the new rate, some the old one. The starting level's clocks need the starting level's supply first; without it nothing is touched.
        ++fails;
        broken = true;
        const uint32_t top = to > at ? to : at;
        if (top < kStartCorner && supply(kCorners[kStartCorner].level) != 0) { pause = kPauseLooks; return; }
        const bool back = clocks(kCorners[kStartCorner], pll);
        if (back && top > kStartCorner) (void)supply(kCorners[kStartCorner].level);
        at = kStartCorner;
    }
};

// What Android's figures say the pictures cost, in core cycles: about twice what this core needs, so only a bound for the measured time below.
// 202..218 per 16x16 block decoding, twice 141..146 encoding, and the firmware's own work for each picture.
constexpr uint64_t workCycles(uint64_t blocksDecoded, uint64_t blocksEncoded, uint64_t pictures) {
    return blocksDecoded * 218u + blocksEncoded * 300u + pictures * 50000u;
}

constexpr uint32_t kScaleTickMs  = 250u;
constexpr uint32_t kDownAfterMs  = 1000u;   // less wanted for this long
constexpr uint32_t kLoadPercent  = 70u;     // of a level's rate, at most: a picture must also be ready in time
constexpr uint32_t kFullPercent  = 85u;     // the level is the limit (a file being converted, a bigger picture): up at once
constexpr uint32_t kMhzPerMbit   = 5u;      // entropy decoding, the most expensive codec (VP9: 90 Mbit/s at 444 MHz)

struct ScaleState {
    uint64_t cycles, bits, busyUs;
    uint32_t atMs, lessSinceMs;
    uint32_t needMhz;
    bool     init, less;
};

inline void scaleRestart(ScaleState &s) { s = {}; }

// Every kScaleTickMs while the core is on; `cycles`, `bits` and `busyUs` (time with something to do) only ever grow. Returns the level to run at.
//
// What is needed is measured: the share of the time the core had work, times its clock. The counted cycles alone are Android's figures,
// about twice what this core needs (measured 96..121 a block with HEVC).
inline uint32_t scaleStep(ScaleState &s, uint32_t nowMs, uint64_t cycles, uint64_t bits, uint64_t busyUs, uint32_t now) {
    if (!s.init) {
        s = {};
        s.init = true;
        s.atMs = nowMs; s.cycles = cycles; s.bits = bits; s.busyUs = busyUs;
        return now;
    }
    const uint32_t dt = nowMs - s.atMs;
    if (dt < kScaleTickMs / 2u) return now;
    const uint64_t vpp = (cycles - s.cycles) / dt / 1000u;                // MHz
    const uint64_t vsp = (bits - s.bits) * kMhzPerMbit / dt / 1000u;      // Mbit/s times MHz per Mbit/s
    const uint64_t most = vpp > vsp ? vpp : vsp, busy = (busyUs - s.busyUs) * kCorners[now].coreMhz / dt / 1000u;
    s.atMs = nowMs; s.cycles = cycles; s.bits = bits; s.busyUs = busyUs;
    s.needMhz = static_cast<uint32_t>(most < busy ? most : busy);
    uint32_t want = 0u;
    while (want < kTopCorner && kCorners[want].coreMhz * kLoadPercent / 100u < s.needMhz) ++want;
    // Full: how much more is wanted cannot be seen from here. At least the starting level.
    if (s.needMhz * 100u >= kCorners[now].coreMhz * kFullPercent && want < kStartCorner) want = kStartCorner;
    if (want >= now) { s.less = false; return want; }
    if (!s.less) { s.less = true; s.lessSinceMs = nowMs; return now; }
    if (nowMs - s.lessSinceMs < kDownAfterMs) return now;
    s.less = false;
    return want;
}

} // namespace opd2515_video
