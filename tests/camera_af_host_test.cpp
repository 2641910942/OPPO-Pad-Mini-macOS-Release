// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515CameraAf.h: focus motor of the rear camera.
// Expected values are from stock OPD2515_16.0.8.310(CN01), not from the header: file offsets are in
// com.qti.sensormodule.ivymain.bin, addresses in camera.qcom.core.so (CamX).
// The search runs against a small optical model: packed BGGR10 frames of a scene whose blur follows the lens.
#include "../board/opd2515/package/Opd2515CameraAf.h"
#include "../board/opd2515/package/Opd2515CameraProto.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace opd2515_cam_af;

static int gFail = 0;

#define EXPECT_EQ(a, b) do { \
    const long long _a = static_cast<long long>(a), _b = static_cast<long long>(b); \
    if (_a != _b) { \
        std::fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _a, #b, _b); \
        ++gFail; \
    } \
} while (0)
#define EXPECT_TRUE(x) EXPECT_EQ(!!(x), true)

static void testMotorCommandsAreStock() {
    // 0x6bd6: slave address 0x18 with the write bit's place included
    EXPECT_EQ(kMotorAddr7 << 1, 0x18);
    // 0xbecc: five writes, 100 us after each
    static const uint8_t stock[5][2] = { {0x02, 0x01}, {0x02, 0x00}, {0x02, 0x02}, {0x06, 0x80}, {0x07, 0x79} };
    EXPECT_EQ(sizeof(kMotorInit) / sizeof(kMotorInit[0]), 5);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(kMotorInit[i].reg, stock[i][0]);
        EXPECT_EQ(kMotorInit[i].val, stock[i][1]);
    }
    EXPECT_EQ(kMotorInitDelayUs, 100);
    // 0xbea4: register 3, word data (high byte first on the wire), no shift. 450 = 0x1c2 is CameraHWConfiguration's
    // position at camera open.
    EXPECT_EQ(kMotorRegDac, 0x03);
    uint8_t b[2];
    encodeDac(450, b);
    EXPECT_EQ(b[0], 0x01);
    EXPECT_EQ(b[1], 0xc2);
    encodeDac(1023, b);
    EXPECT_EQ(b[0], 0x03);
    EXPECT_EQ(b[1], 0xff);
}

static void testRange() {
    // initialCode 40, macroStepBoundary 416, codePerStep 1: 40 + 415 = 455
    EXPECT_EQ(kDefaultRange.lo, 40);
    EXPECT_EQ(kDefaultRange.hi, 40 + 415);
    EXPECT_TRUE(dacInRange(kDefaultRange, 450));      // stock's own first position
    EXPECT_TRUE(!dacInRange(kDefaultRange, 39));
    EXPECT_TRUE(!dacInRange(kDefaultRange, 456));

    // CalibrateActuatorDriverData by hand: near 400 (0x190), far 150 (0x096), span 250:
    // far - 0.22 * 250 = 95, near + 0.24 * 250 = 460
    AfRange r = kDefaultRange;
    const uint8_t good[4] = { 0x01, 0x90, 0x00, 0x96 };
    EXPECT_TRUE(rangeFromEeprom(good, &r));
    EXPECT_EQ(r.lo, 95);
    EXPECT_EQ(r.hi, 460);
    EXPECT_EQ(r.inf, 150);
    EXPECT_TRUE(r.calibrated);

    // Kept inside the 10 bits: near 900, far 100, span 800: 100 - 176 -> 0, 900 + 192 -> 1023
    const uint8_t wide[4] = { 0x03, 0x84, 0x00, 0x64 };
    EXPECT_TRUE(rangeFromEeprom(wide, &r));
    EXPECT_EQ(r.lo, 0);
    EXPECT_EQ(r.hi, 1023);

    // The rear module of the tablet of the test: near 0x2a5 = 677, far 0x18d = 397, span 280: 397 - 61.6, 677 + 67.2
    const uint8_t pad[4] = { 0x02, 0xa5, 0x01, 0x8d };
    EXPECT_TRUE(rangeFromEeprom(pad, &r));
    EXPECT_EQ(r.lo, 336);
    EXPECT_EQ(r.hi, 744);
    EXPECT_EQ(r.inf, 397);

    // 64 codes between near and far are the least that counts
    const uint8_t least[4] = { 0x01, 0x40, 0x01, 0x00 }, less[4] = { 0x01, 0x3f, 0x01, 0x00 };
    EXPECT_TRUE(rangeFromEeprom(least, &r));
    EXPECT_TRUE(!rangeFromEeprom(less, &r));

    // Empty, erased, swapped or byte-swapped data changes nothing
    const uint8_t bad[6][4] = {
        { 0, 0, 0, 0 }, { 0xff, 0xff, 0xff, 0xff }, { 0x00, 0x96, 0x01, 0x90 }, { 0x90, 0x01, 0x96, 0x00 },
        { 0x01, 0x90, 0x00, 0x00 }, { 0x04, 0x00, 0x01, 0x8d },      // the last: 1024 does not fit into 10 bits
    };
    for (const auto &raw : bad) {
        AfRange k = kDefaultRange;
        EXPECT_TRUE(!rangeFromEeprom(raw, &k));
        EXPECT_EQ(k.lo, 40);
        EXPECT_EQ(k.hi, 455);
        EXPECT_TRUE(!k.calibrated);
    }
}

static void testPark() {
    // CamX ParkLens (0xade964) with its default of 4 steps, traced by hand from code 450 and far end 40
    static const uint16_t want[4] = { 40, 30, 23, 18 };
    uint16_t p = 450;
    for (uint16_t w : want) { p = nextParkDac(p, 40); EXPECT_EQ(p, w); }
    EXPECT_EQ(kParkSteps, 4);
    EXPECT_EQ(kParkStepMs, 10);
    EXPECT_EQ(nextParkDac(3, 40), 0);
    EXPECT_EQ(nextParkDac(0, 40), 0);
    for (uint32_t c = 0; c <= kMotorDacMax; ++c) EXPECT_TRUE(nextParkDac(static_cast<uint16_t>(c), 40) <= c);
}

static void testParse() {
    uint32_t v = 7;
    EXPECT_TRUE(parseDac("0", 1023, &v) && v == 0);
    EXPECT_TRUE(parseDac("1023", 1023, &v) && v == 1023);
    v = 7;
    static const char *const bad[] = { "", "1024", "-1", "12a", " 5", "4294967297", "99999999999999999999" };
    for (const char *s : bad) {
        EXPECT_TRUE(!parseDac(s, 1023, &v));
        EXPECT_EQ(v, 7);
    }
}

// ---- Sharpness ----
constexpr uint32_t kW = 480u, kH = 360u, kStride = 608u, kBlack = 64u;   // 600 bytes of pixels, padded rows

static void putPixel(std::vector<uint8_t> &f, uint32_t x, uint32_t y, uint32_t v) {
    uint8_t *g = f.data() + y * kStride + (x / 4u) * 5u;
    const uint32_t lane = x & 3u;
    g[lane] = static_cast<uint8_t>(v >> 2);
    g[4] = static_cast<uint8_t>((g[4] & ~(3u << (2u * lane))) | ((v & 3u) << (2u * lane)));
}

static AfMeasure stripes(uint32_t a, uint32_t b, bool onlyOutside) {
    std::vector<uint8_t> f(kStride * kH, 0u);
    for (uint32_t y = 0; y < kH; ++y) for (uint32_t x = 0; x < kW; ++x) {
        const bool middle = x >= kW / 3u && x < kW * 2u / 3u && y >= kH / 3u && y < kH * 2u / 3u;
        putPixel(f, x, y, (onlyOutside && middle) ? a : ((x & 2u) ? b : a));
    }
    return measureSharpness(f.data(), kW, kH, kStride, kBlack);
}

static void testSharpness() {
    // Greens 264 and 164 side by side over black 64: mean 150, difference 100, sums all equal:
    // 100^2 * 65536 / 150^2 = 29127.1
    AfMeasure m = stripes(264, 164, false);
    EXPECT_EQ(m.mean, 150);
    EXPECT_EQ(m.sharp, 29127);
    // Twice the light, same scene: 200^2 * 65536 / 300^2, the same number
    m = stripes(464, 264, false);
    EXPECT_EQ(m.mean, 300);
    EXPECT_EQ(m.sharp, 29127);
    // Only the middle counts; an even area has no sharpness; no light, no number
    EXPECT_EQ(stripes(264, 164, true).sharp, 0);
    EXPECT_EQ(stripes(300, 300, false).sharp, 0);
    m = stripes(60, 40, false);
    EXPECT_EQ(m.sharp, 0);
    EXPECT_EQ(m.mean, 0);
    // The low bits: B 1000, Gb 267, B 1001, Gb 166: mean 216 - 64 = 152, 101^2 * 65536 / 152^2 = 28935.8
    std::vector<uint8_t> f(kStride * kH, 0u);
    static const uint32_t lanes[4] = { 1000u, 267u, 1001u, 166u };
    for (uint32_t y = 0; y < kH; ++y) for (uint32_t x = 0; x < kW; ++x) putPixel(f, x, y, lanes[x & 3u]);
    m = measureSharpness(f.data(), kW, kH, kStride, kBlack);
    EXPECT_EQ(m.mean, 152);
    EXPECT_EQ(m.sharp, 28935);
    EXPECT_EQ(measureSharpness(nullptr, kW, kH, kStride, kBlack).sharp, 0);

    // The size of the real frames, black and white side by side: greens 1023 and 64, mean 543 - 64 = 479, difference 959:
    // 959^2 * 65536 / 479^2 = 262691.6
    constexpr uint32_t w = 2104u, h = 1560u, stride = 2640u;
    std::vector<uint8_t> big(stride * h, 0u);
    for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 1; x < w; x += 4u) {
        uint8_t *g = big.data() + y * stride + (x / 4u) * 5u;
        g[1] = 0xffu; g[3] = 64u >> 2; g[4] = 3u << 2;
    }
    m = measureSharpness(big.data(), w, h, stride, kBlack);
    EXPECT_EQ(m.mean, 479);
    EXPECT_EQ(m.sharp, 262691);
    // One step above black: 130^2 * 65536 is more than the search is told
    m = stripes(130, 0, false);
    EXPECT_EQ(m.mean, 1);
    EXPECT_EQ(m.sharp, 40000000);
}

// ---- Search against the model ----
struct Sim {
    AfSearch s = {};
    double focus = 240.0;       // code at which the scene is sharp
    double contrast = 1.0;      // 0: a white wall
    double light = 1.0;
    double late = 0.0;          // part of the exposure behind the move of the lens: 0 long, 1 short exposure
    double play = 0.0;          // the lens stops this many codes before its place, on the side it comes from
    double shake = 0.0;         // the picture jumps by this many pixels from frame to frame
    double shift = 0.0;         // place of the subject
    double noise = 1.0;
    double lens = 0.0;          // where the lens stands
    double shown = 0.0;         // where it stood before the last move
    double worst = 0.0;         // blur in pixels, the most since it was set to 0
    double way = 0.0;
    uint32_t seed = 1u, scene = 7u;
    uint32_t frames = 0u, moves = 0u, outside = 0u, held = 0u;
    std::vector<uint8_t> f = std::vector<uint8_t>(kStride * kH, 0u);

    uint32_t rnd() { seed = seed * 1103515245u + 12345u; return (seed >> 16) & 0x7fffu; }
    // One pixel for each 12 codes: 3.38 mm focal length (CameraHWConfiguration.config 2168), 279 codes between 5 m and 100 mm
    // on the tablet of the test, pixels of 2.24 um in the binned mode; the aperture of f/2.2 is an assumption.
    double blur() const { return std::fabs(lens - focus) / 12.0; }

    void render(double before, double after) {
        // Bars of irregular brightness in 8 different rows, blurred by a box that grows with the distance from the focus.
        constexpr uint32_t kRows = 8u;
        static double row[kRows][kW];
        const double at = shift + shake * (static_cast<double>(rnd()) / 16383.5 - 1.0);
        for (uint32_t r = 0; r < kRows; ++r) {
            double bar[kW + 1], sum[kW + 2];
            sum[0] = 0.0;
            for (uint32_t x = 0; x <= kW; ++x) {
                const uint32_t n = static_cast<uint32_t>(static_cast<int32_t>(x) + static_cast<int32_t>(std::floor(at)) + 100000) / 9u;
                uint32_t q = (n * 2654435761u) ^ ((scene * kRows + r) * 40503u);
                q = q * 1103515245u + 12345u;
                q ^= q >> 13;
                bar[x] = ((q >> 8) & 0xffu) / 255.0;
                sum[x + 1] = sum[x] + bar[x];
            }
            const auto upTo = [&](double x) {
                if (x < 0.0) x = 0.0;
                if (x > kW) x = kW;
                const uint32_t i = static_cast<uint32_t>(x);
                return sum[i] + (x - i) * bar[i];
            };
            const auto box = [&](double x, double code) {
                const double half = 0.8 + std::fabs(code - focus) / 12.0;
                return (upTo(x + 0.5 + half) - upTo(x + 0.5 - half)) / (2.0 * half);
            };
            for (uint32_t x = 0; x < kW; ++x) {
                const double v = (1.0 - late) * box(x, before) + late * box(x, after);
                row[r][x] = 220.0 * light * (1.0 + contrast * (v - 0.5));
            }
        }
        for (uint32_t y = kH / 3u; y < kH * 2u / 3u; y += 4u) for (uint32_t x = 1u; x < kW; x += 2u) {
            const double n = noise * (static_cast<double>(rnd() % 7u) - 3.0) * std::sqrt(light);
            const double p = kBlack + row[(y / 4u) % kRows][x] + n;
            putPixel(f, x, y, p < 0.0 ? 0u : (p > 1023.0 ? 1023u : static_cast<uint32_t>(p)));
        }
    }

    void frame(bool exposureSteady = true) {
        ++frames;
        if (holdsExposure(s)) ++held;
        if (blur() > worst) worst = blur();
        const double before = shown;
        shown = lens;                       // the next frame is exposed from now on
        if (!needsFrame(&s)) return;
        render(before, lens);
        const int32_t dac = onMeasure(&s, measureSharpness(f.data(), kW, kH, kStride, kBlack), exposureSteady);
        if (dac < 0) return;
        ++moves;
        if (!dacInRange(s.range, static_cast<uint32_t>(dac))) ++outside;
        const double was = lens;
        if (lens < dac - play) lens = dac - play;
        else if (lens > dac + play) lens = dac + play;
        way += std::fabs(lens - was);
    }
    void run(uint32_t n) { while (n--) frame(); }
    uint32_t runUntil(uint8_t phase, uint32_t most) {
        uint32_t n = 0u;
        while (s.phase != phase && n < most) { frame(); ++n; }
        return n;
    }
    void count() { frames = moves = 0u; worst = way = 0.0; }
    double off() const { return std::fabs(lens - focus); }
};

static const AfRange kCal = { 95u, 460u, 150u, true };
static const AfRange kPad = { 336u, 744u, 397u, true };    // see testRange

static void testFirstPlaceAndLongWay() {
    // CameraHWConfiguration.config: 450 at the start, which is about half a metre with this calibration. Where 450 would be
    // the near end, the far code.
    EXPECT_EQ(firstDac(kPad), 450);
    EXPECT_EQ(firstDac(kDefaultRange), 40);
    EXPECT_EQ(firstDac(kCal), 150);

    // movePercentTable: 5 entries, 0.6 in each. 300 codes by hand: 180, 72, 28, 12, the last 8 at once
    AfSearch s = {};
    beginSearch(&s, kPad, kAfOn, 400u);
    static const int32_t want[] = { 580, 652, 680, 692, 700 };
    int32_t got = detail::travelTo(&s, 700u, kAfBack);
    for (int32_t w : want) {
        EXPECT_EQ(got, w);
        got = detail::travel(&s);
    }
    static const int32_t back[] = { 520, 448, 420, 408, 400 };
    got = detail::travelTo(&s, 400u, kAfBack);
    for (int32_t w : back) {
        EXPECT_EQ(got, w);
        got = detail::travel(&s);
    }
}

static void testFindsFocus() {
    // The lens must be nearer than one pixel of blur wherever the subject is and wherever the lens begins.
    static const AfRange ranges[] = { kDefaultRange, kCal, kPad };
    for (const AfRange &range : ranges) for (uint32_t from = 0u; from <= range.hi; from += range.hi / 2u) {
        for (uint32_t at = range.lo + 8u; at + 8u <= range.hi; at += 23u) {
            Sim sim;
            sim.focus = at;
            sim.scene = at;
            sim.lens = sim.shown = from;
            beginSearch(&sim.s, range, kAfOn, static_cast<uint16_t>(from));
            const uint32_t n = sim.runUntil(kAfHold, 200u);
            EXPECT_EQ(sim.s.phase, kAfHold);
            EXPECT_TRUE(sim.s.focused);
            EXPECT_TRUE(n < 90u);
            EXPECT_EQ(sim.outside, 0);
            if (sim.off() > 6.0) {
                std::fprintf(stderr, "FAIL: focus at %u, lens from %u to %.0f\n", at, from, sim.lens);
                ++gFail;
            }
            const uint32_t moved = sim.moves;
            sim.run(600u);                  // 20 s of the same scene: no pumping
            EXPECT_EQ(sim.moves, moved);
            EXPECT_EQ(sim.s.sweeps, 1);
        }
    }
}

// Sharp at 600 and no difference to feel far from it, 1 % more towards the far end: the first climb goes down and has to
// turn round. That has to work from every place, also when the climb begins at the very end of the range (358 here).
static void testTurnsFromEveryPlace() {
    for (uint32_t from = kPad.lo; from <= kPad.hi; ++from) {
        AfSearch s = {};
        beginSearch(&s, kPad, kAfOnce, static_cast<uint16_t>(from));
        uint32_t lens = from, shown = from;
        for (uint32_t n = 0; n < 400u && s.phase != kAfIdle; ++n) {
            const uint32_t at = shown;
            shown = lens;
            if (!needsFrame(&s)) continue;
            const uint32_t d = at > 600u ? at - 600u : 600u - at;
            const uint32_t v = d <= 100u ? 6000u - d * 40u : 2000u - (at < 500u ? at - kPad.lo : 0u) / 4u;
            const int32_t to = onMeasure(&s, { v, 200u }, true);
            if (to >= 0) lens = static_cast<uint32_t>(to);
        }
        if (!s.focused || s.pos < 586u || s.pos > 614u) {
            std::fprintf(stderr, "FAIL: from %u to %u, focused=%d\n", from, s.pos, s.focused);
            ++gFail;
        }
    }
}

// The subject jumps from one distance to another. What can be seen: how far out of focus the picture gets on the way beyond
// what the jump did (never more than one coarse step, 3 pixels), and how long it takes.
static void testCalmOnTheWay() {
    struct Cond { const char *name; double late, play, shake, noise, contrast; };
    static const Cond conds[] = {
        { "short exposure", 1.0, 0.0, 0.0, 1.0, 1.0 }, { "long exposure", 0.0, 0.0, 0.0, 1.0, 1.0 },
        { "lens with play", 0.5, 5.0, 0.0, 1.0, 1.0 }, { "hand shake",    0.5, 3.0, 3.0, 1.0, 1.0 },
        { "dim",            0.3, 3.0, 1.0, 4.0, 1.0 }, { "little contrast", 0.5, 3.0, 1.0, 1.0, 0.4 },
    };
    for (const Cond &c : conds) {
        uint32_t n = 0u, frames = 0u;
        for (double from = 400.0; from <= 690.0; from += 72.0) for (double to = 400.0; to <= 690.0; to += 41.0) {
            if (std::fabs(from - to) < 30.0) continue;
            Sim sim;
            sim.late = c.late; sim.play = c.play; sim.shake = c.shake; sim.noise = c.noise; sim.contrast = c.contrast;
            sim.focus = from;
            sim.scene = 17u;
            beginSearch(&sim.s, kPad, kAfOn, 0u);
            sim.runUntil(kAfHold, 200u);
            sim.run(60u);
            sim.focus = to;
            sim.count();
            const double jump = sim.blur();
            sim.runUntil(kAfTrim, 60u);
            sim.runUntil(kAfHold, 100u);
            frames += sim.frames;
            ++n;
            if (!sim.s.focused || sim.off() > 14.0 || sim.worst > jump + 3.0 || sim.frames > 90u) {
                std::fprintf(stderr, "FAIL: %s, %.0f to %.0f: lens %.0f, blur %.1f after %.1f, %u frames\n",
                             c.name, from, to, sim.lens, sim.worst, jump, sim.frames);
                ++gFail;
            }
        }
        if (frames > n * 50u) {
            std::fprintf(stderr, "FAIL: %s: %u frames on average\n", c.name, frames / n);
            ++gFail;
        }
    }
}

// One minute in front of somebody who does not sit still, at an unchanged distance.
static void testSomebodyMoves() {
    for (uint32_t k = 0u; k < 6u; ++k) {
        Sim sim;
        sim.late = 0.5; sim.play = 3.0; sim.shake = 1.0;
        sim.scene = 11u * k + 3u;
        sim.focus = 420.0 + 40.0 * k;
        beginSearch(&sim.s, kPad, kAfOn, 0u);
        sim.runUntil(kAfHold, 200u);
        sim.count();
        for (uint32_t i = 0; i < 1800u; ++i) {
            sim.shift = 12.0 * std::sin(i / 20.0) + 5.0 * std::sin(i / 7.0);
            sim.contrast = 0.8 + 0.2 * std::sin(i / 31.0);
            sim.frame();
        }
        if (sim.worst > 5.0 || sim.moves > 180u) {
            std::fprintf(stderr, "FAIL: scene %u: %.1f pixels, %u moves\n", k, sim.worst, sim.moves);
            ++gFail;
        }
        EXPECT_TRUE(sim.off() <= 14.0);
    }

    // The sharpness jumps, the distance does not: every look finds the lens in the right place, so the looks get rarer
    Sim sim;
    sim.focus = 500.0;
    beginSearch(&sim.s, kPad, kAfOn, 0u);
    sim.runUntil(kAfHold, 200u);
    sim.count();
    uint32_t first = 0u, second = 0u;
    for (uint32_t i = 0; i < 1800u; ++i) {
        sim.contrast = (i / 40u) % 2u ? 0.6 : 1.0;
        const uint32_t was = sim.s.sweeps;
        sim.frame();
        if (sim.s.sweeps != was) ((i < 900u) ? first : second)++;
    }
    EXPECT_TRUE(sim.s.already >= 2u);
    EXPECT_TRUE(first <= 4u);
    EXPECT_EQ(second, 0);
    EXPECT_TRUE(sim.worst <= 2.0);
    // A real change ends the patience at once: 4 looks of 4 frames, 3 to see it is steady
    sim.contrast = 1.0;
    sim.focus = 650.0;
    EXPECT_TRUE(sim.runUntil(kAfTrim, 200u) <= 20u);
    sim.runUntil(kAfHold, 200u);
    EXPECT_TRUE(sim.off() <= 6.0);
    // and the next look comes early again
    sim.contrast = 0.8;
    EXPECT_TRUE(sim.runUntil(kAfTrim, 200u) <= 20u);
}

static void testNothingToFocusOn() {
    Sim wall;
    wall.contrast = 0.0;
    beginSearch(&wall.s, kCal, kAfOn, 0u);
    wall.run(150u);
    EXPECT_EQ(wall.s.phase, kAfHold);
    EXPECT_TRUE(!wall.s.focused);
    EXPECT_EQ(wall.s.flat, 1);
    EXPECT_EQ(wall.lens, 150);              // the code for 5 m
    wall.run(900u);
    EXPECT_EQ(wall.s.sweeps, 1);

    // The light on the wall changes a little every two seconds, the exposure leaves it alone: that is no reason to walk the
    // range again and again. A real subject is found soon all the same
    for (double noise : { 1.0, 3.0 }) for (double dim : { 0.75, 0.6 }) for (uint32_t seed = 1u; seed <= 6u; ++seed) {
        Sim sun;
        sun.contrast = 0.0;
        sun.noise = noise;
        sun.seed = seed;
        beginSearch(&sun.s, kPad, kAfOn, 0u);
        for (uint32_t i = 0; i < 1800u; ++i) { sun.light = (i / 60u) % 2u ? dim : 1.0; sun.frame(); }
        EXPECT_TRUE(sun.s.sweeps <= 4u && sun.moves <= 160u);
        EXPECT_TRUE(!sun.s.focused);
        sun.light = 1.0;
        sun.contrast = 1.0;
        sun.focus = 640.0;
        EXPECT_TRUE(sun.runUntil(kAfTrim, 200u) <= (noise < 2.0 ? 20u : 140u));   // far out of focus it is hardly more than strong noise
        sun.runUntil(kAfHold, 200u);
        EXPECT_TRUE(sun.s.focused && sun.off() <= 6.0);
        // and from then on it is a subject like any other: the looks get rarer when they find nothing new
        uint32_t late = 0u;
        for (uint32_t i = 0; i < 1800u; ++i) {
            sun.contrast = (i / 40u) % 2u ? 0.6 : 1.0;
            const uint32_t was = sun.s.sweeps;
            sun.frame();
            if (sun.s.sweeps != was && i >= 900u) ++late;
        }
        EXPECT_EQ(late, 0);
        // The next stream knows nothing of this one
        sun.s.fails = 3u;
        sun.s.none = 77u;
        beginSearch(&sun.s, kPad, kAfOn, 0u);
        EXPECT_TRUE(sun.s.kept == 0u && sun.s.fails == 0u && sun.s.none == 0u && !sun.s.givenUp);
    }

    Sim night;
    night.light = 0.04;                     // 9 of 1023 above black
    beginSearch(&night.s, kPad, kAfOn, 0u);
    night.run(600u);
    EXPECT_EQ(night.moves, 1);              // off the rest, to the first place
    EXPECT_EQ(night.lens, 450);
    beginSearch(&night.s, kPad, kAfOnce, 450u);
    night.run(100u);
    EXPECT_EQ(night.moves, 1);
    EXPECT_EQ(night.s.gaveUp, 1);
    EXPECT_EQ(night.s.mode, kAfOff);
}

static void testSceneChanges() {
    Sim sim;
    sim.focus = 130.0;
    beginSearch(&sim.s, kDefaultRange, kAfOn, 0u);
    sim.runUntil(kAfHold, 200u);
    EXPECT_TRUE(sim.off() <= 6.0);

    // A hand for less than half a second (12 frames, at most 3 looks): the lens stays
    const uint32_t moved = sim.moves;
    sim.focus = 420.0; sim.run(12u);
    sim.focus = 130.0; sim.run(300u);
    EXPECT_EQ(sim.moves, moved);
    // Nor do several short ones add up
    for (int i = 0; i < 6; ++i) {
        sim.focus = 420.0; sim.run(10u);
        sim.focus = 130.0; sim.run(40u);
    }
    EXPECT_EQ(sim.moves, moved);

    // Something near, and it stays: one new search, focused again
    sim.focus = 400.0;
    sim.run(200u);
    EXPECT_EQ(sim.s.phase, kAfHold);
    EXPECT_EQ(sim.s.sweeps, 2);
    EXPECT_TRUE(sim.off() <= 6.0);
    sim.run(600u);
    EXPECT_EQ(sim.s.sweeps, 2);

    // Somebody else at another distance passes, also while the lens is on its way: it comes back to the first one
    for (uint32_t k = 0u; k < 4u; ++k) for (uint32_t len = 10u; len <= 80u; len += 10u) for (double d = -90.0; d <= 90.0; d += 180.0) {
        Sim pass;
        pass.late = 0.5; pass.play = 3.0; pass.shake = 1.0;
        pass.scene = 11u * k + 3u;
        pass.focus = 450.0 + 50.0 * k;
        beginSearch(&pass.s, kPad, kAfOn, 0u);
        pass.runUntil(kAfHold, 200u);
        pass.run(30u);
        pass.focus += d; pass.scene += 900u; pass.run(len);
        pass.focus -= d; pass.scene -= 900u; pass.run(300u);
        EXPECT_EQ(pass.s.phase, kAfHold);
        EXPECT_TRUE(pass.s.focused && pass.off() <= 14.0);
    }

    // Light alone (the exposure has not followed yet) is no reason to move
    const uint32_t still = sim.moves;
    sim.light = 0.6; sim.run(200u);
    EXPECT_EQ(sim.moves, still);

    // Nor is the dark, however long
    sim.light = 0.04; sim.run(400u);
    EXPECT_EQ(sim.moves, still);
    sim.light = 0.6; sim.run(100u);
    EXPECT_EQ(sim.moves, still);

    // Coming nearer slowly: the lens follows, and the picture never gets as soft as when it walks the range
    sim.light = 1.0;
    sim.focus = 100.0;
    sim.run(300u);
    sim.count();
    for (uint32_t i = 0; i < 900u; ++i) { sim.focus = 100.0 + i * 0.3; sim.frame(); }
    sim.run(100u);
    EXPECT_TRUE(sim.off() <= 14.0);
    EXPECT_TRUE(sim.worst <= 6.0);
}

static void testLightDuringTheSearch() {
    // The light changes in the middle of the climb: the lens stands still until it is steady, then goes on from there
    Sim sim;
    sim.focus = 420.0;
    beginSearch(&sim.s, kDefaultRange, kAfOn, 0u);
    sim.runUntil(kAfClimb, 50u);
    sim.run(5u);
    const double at = sim.lens;
    sim.light = 2.0;
    sim.runUntil(kAfSteady, 5u);
    EXPECT_TRUE(!holdsExposure(sim.s));
    EXPECT_TRUE(std::fabs(sim.lens - at) <= climbStep(sim.s));
    const double stood = sim.lens;
    for (int i = 0; i < 20; ++i) sim.frame(false);      // the exposure follows the light
    EXPECT_EQ(sim.lens, stood);
    for (uint32_t i = 0; i < 200u && sim.s.phase != kAfHold; ++i) {
        sim.frame();
        EXPECT_TRUE(sim.lens >= stood - 2.0 * trimStep(sim.s));
    }
    EXPECT_EQ(sim.s.disturbed, 1);
    EXPECT_EQ(sim.s.sweeps, 2);
    EXPECT_TRUE(sim.s.focused && sim.off() <= 6.0);

    // The scene moves between the climb and the last look: search again, from here
    Sim late;
    late.focus = 120.0;
    beginSearch(&late.s, kDefaultRange, kAfOn, 0u);
    late.runUntil(kAfFinal, 200u);
    late.focus = 380.0;
    late.runUntil(kAfHold, 200u);
    EXPECT_EQ(late.s.disturbed, 1);
    EXPECT_TRUE(late.s.focused && late.off() <= 6.0);

    // Light that never rests ends the search where the lens is, not in an endless one
    Sim disco;
    disco.focus = 420.0;
    beginSearch(&disco.s, kCal, kAfOn, 0u);
    uint32_t n = 0u;
    for (; n < 400u && disco.s.phase != kAfHold; ++n) {
        disco.light = (n / 9u) % 2u ? 2.0 : 0.7;
        disco.frame();
    }
    EXPECT_EQ(disco.s.phase, kAfHold);
    EXPECT_TRUE(!disco.s.focused);
    EXPECT_EQ(disco.s.disturbed, kAfTries);
    EXPECT_TRUE(disco.lens >= 150.0 - 2.0 * trimStep(disco.s));

    // Not for good: when it is calm it searches again, after a second or so, and one disturbance does not end that search
    Sim calm;
    calm.focus = 640.0;
    beginSearch(&calm.s, kPad, kAfOn, 0u);
    const auto unrest = [&calm](uint32_t every) {
        const uint32_t was = calm.s.disturbed;
        uint32_t k = 0u;
        for (; k < 900u && (calm.s.phase != kAfHold || calm.s.disturbed == was); ++k) {
            calm.light = (k / every) % 2u ? 2.0 : 0.7;
            calm.frame();
        }
        EXPECT_TRUE(calm.s.phase == kAfHold && !calm.s.focused);
    };
    unrest(6u);
    EXPECT_EQ(calm.s.disturbed, 3);
    EXPECT_TRUE(calm.off() > 24.0);         // two pixels of blur and more
    uint32_t wait = calm.runUntil(kAfTrim, 400u);
    EXPECT_TRUE(wait >= 28u && wait <= 60u);
    calm.light *= 2.0;
    calm.runUntil(kAfSteady, 10u);
    EXPECT_EQ(calm.s.phase, kAfSteady);
    calm.runUntil(kAfHold, 300u);
    EXPECT_TRUE(calm.s.focused && calm.off() <= 6.0);
    const uint32_t stays = calm.moves;
    calm.run(600u);
    EXPECT_EQ(calm.moves, stays);
    // Two disturbances in one search do not count for the next one
    const auto disturb = [&calm] {
        for (uint32_t i = 0; i < 200u && !(calm.s.phase == kAfClimb || calm.s.phase == kAfTrim); ++i) calm.frame();
        calm.light = calm.light > 1.0 ? 0.7 : 2.0;
        calm.runUntil(kAfSteady, 10u);
        EXPECT_EQ(calm.s.phase, kAfSteady);
    };
    calm.focus = 480.0;
    disturb();
    disturb();
    calm.runUntil(kAfHold, 300u);
    EXPECT_TRUE(calm.s.focused && calm.off() <= 6.0);
    calm.focus = 640.0;
    disturb();
    disturb();
    calm.runUntil(kAfHold, 300u);
    EXPECT_TRUE(calm.s.focused && calm.off() <= 6.0);
    // As long as nothing is calm it waits, and each time it has to give up it waits longer: 8, 16, 32, 64, 64 looks of 4 frames
    calm.focus = 420.0;
    unrest(6u);
    for (uint32_t looks : { 8u, 16u, 32u, 64u, 64u }) {
        const uint32_t still = calm.moves;
        for (uint32_t i = 0; i < 300u; ++i) { calm.scene = 100u + i / 12u; calm.contrast = (i / 12u) % 2u ? 0.4 : 1.0; calm.frame(); }
        EXPECT_EQ(calm.moves, still);
        calm.contrast = 1.0;
        wait = calm.runUntil(kAfTrim, 600u);
        EXPECT_TRUE(wait + 8u >= looks * 4u && wait <= looks * 4u + 20u);
        unrest(6u);
    }
    calm.light = 1.0;
    calm.run(600u);
    EXPECT_TRUE(calm.s.focused && calm.off() <= 6.0);
}

// The search against a plain curve: sharpness by the code of the lens and by the number of the look.
struct Curve {
    AfSearch s = {};
    uint32_t looks = 0u, held = 0u, moves = 0u, high = 0u, low = 1023u;
    template <typename F> uint32_t run(uint16_t from, F sharpAt, uint32_t most = 400u) {
        beginSearch(&s, kPad, kAfOnce, from);
        uint32_t n = 0u, lens = from, shown = from;
        for (; n < most && s.phase != kAfIdle; ++n) {
            const uint32_t at = shown;
            shown = lens;
            if (holdsExposure(s)) ++held;
            if (!needsFrame(&s)) continue;
            const AfMeasure m = { sharpAt(at, looks++), 200u };
            const int32_t dac = onMeasure(&s, m, true);
            if (dac < 0) continue;
            ++moves;
            lens = static_cast<uint32_t>(dac);
            EXPECT_TRUE(dacInRange(kPad, lens));
            if (lens > high) high = lens;
            if (lens < low) low = lens;
        }
        EXPECT_EQ(s.phase, kAfIdle);
        EXPECT_TRUE(s.climbs <= kAfTries);
        EXPECT_TRUE(s.trailN <= kAfTrailMax);
        return n;
    }
};
static uint32_t apart(uint32_t a, uint32_t b) { return a > b ? a - b : b - a; }

static void testCurves() {
    // Nothing to feel around the start, the top far behind: up to the near end first, then the other way
    for (uint16_t from : { uint16_t(560), uint16_t(620) }) {
        Curve c;
        c.run(from, [](uint32_t at, uint32_t) { const uint32_t d = apart(at, 390u); return d > 100u ? 1000u : 5000u - d * 40u; });
        EXPECT_TRUE(c.s.focused);
        EXPECT_EQ(c.s.turns, 1);
        EXPECT_TRUE(apart(c.s.pos, 390u) <= 6u);
    }
    // The curve falls slowly behind the top, 3 % for each step of the climb: 10 % less twice is enough to turn back.
    // By hand: 4 steps to lose 10 %, one more look, one frame of delay.
    Curve slow;
    slow.run(450u, [](uint32_t at, uint32_t) { return at < 560u ? 5000u - (560u - at) * 30u : 5000u - (at - 560u) * 9u; });
    EXPECT_TRUE(slow.s.focused);
    EXPECT_TRUE(slow.high <= 560u + 7u * 17u);
    // At the very ends of the range
    for (uint32_t end : { 336u, 744u }) {
        Curve c;
        c.run(560u, [&](uint32_t at, uint32_t) { return 9000u - apart(at, end) * 20u; });
        EXPECT_TRUE(c.s.focused && apart(c.s.pos, end) <= 6u);
    }
    // The picture gets a little less sharp for good just before the last look: one pass from the other side, no more
    Curve less;
    bool over = false;
    less.run(500u, [&](uint32_t at, uint32_t) {
        if (less.s.phase == kAfFinal) over = true;
        return (9000u - apart(at, 500u) * 200u) * (over ? 8u : 10u) / 10u;
    });
    EXPECT_TRUE(less.s.focused);
    EXPECT_TRUE(less.moves <= 6u);
    // Never steady for a moment: after a second it starts all the same
    Curve restless;
    uint32_t firstMove = 0u;
    restless.run(500u, [&](uint32_t at, uint32_t look) {
        if (firstMove == 0u && restless.s.phase != kAfSteady) firstMove = look;
        return (9000u - apart(at, 500u) * 60u) * ((look & 1u) && restless.s.phase == kAfSteady ? 7u : 10u) / 10u;
    });
    EXPECT_TRUE(firstMove >= 25u && firstMove <= 35u);
    // The same twice is not steady yet
    Curve pairs;
    firstMove = 0u;
    pairs.run(500u, [&](uint32_t at, uint32_t look) {
        if (firstMove == 0u && pairs.s.phase != kAfSteady) firstMove = look;
        return (9000u - apart(at, 500u) * 60u) * ((look & 2u) && pairs.s.phase == kAfSteady ? 7u : 10u) / 10u;
    });
    EXPECT_TRUE(firstMove >= 25u && firstMove <= 35u);
    // Always better than before, wherever the lens goes: it ends, and the exposure is held for the 90 looks, the
    // frames between them that are not looked at, and the last way
    Curve more;
    double v = 1000.0;
    more.run(400u, [&](uint32_t, uint32_t) { v *= 1.04; return static_cast<uint32_t>(v); });
    EXPECT_TRUE(more.held <= 130u);
    EXPECT_TRUE(!more.s.focused);
}

// While it watches: a search that takes too long is given up, not believed, and tried again when the picture is calm.
static void testTooLong() {
    AfSearch s = {};
    beginSearch(&s, kPad, kAfOn, 500u);
    uint32_t top = 500u, lens = 500u, shown = 500u, looks = 0u;
    double v = 0.0;
    const auto frames = [&](uint32_t most, uint8_t until) {
        uint32_t n = 0u;
        for (; n < most && s.phase != until; ++n) {
            const uint32_t at = shown;
            shown = lens;
            if (!needsFrame(&s)) continue;
            ++looks;
            if (v != 0.0) v *= 1.04;
            const int32_t to = onMeasure(&s, { v != 0.0 ? static_cast<uint32_t>(v) : 9000u - apart(at, top) * 30u, 200u }, true);
            if (to >= 0) lens = static_cast<uint32_t>(to);
        }
        return n;
    };
    (void)frames(200u, kAfHold);
    EXPECT_TRUE(s.focused && apart(lens, 500u) <= 6u);
    v = 1000.0;                             // always better than before, wherever the lens goes
    (void)frames(100u, kAfTrim);
    (void)frames(400u, kAfHold);
    EXPECT_EQ(s.phase, kAfHold);
    EXPECT_TRUE(!s.focused && s.spent > 90u);
    v = 0.0;
    top = 640u;
    const uint32_t wait = frames(400u, kAfTrim);
    EXPECT_TRUE(wait >= 28u && wait <= 60u);
    (void)frames(200u, kAfHold);
    if (!s.focused || apart(lens, 640u) > 6u) { std::fprintf(stderr, "FAIL: lens %u, focused %d, sweeps %u\n", lens, s.focused, s.sweeps); ++gFail; }
}

static void testEverySearchEnds() {
    // Numbers without any sense, as from a picture that changes all the time: the search ends, inside the range, and the
    // lens does not stay behind on a long way.
    uint32_t seed = 5u;
    for (uint32_t k = 0u; k < 300u; ++k) {
        AfSearch s = {};
        beginSearch(&s, kPad, kAfOnce, static_cast<uint16_t>(336u + k));
        uint32_t n = 0u;
        for (; n < 400u && s.phase != kAfIdle; ++n) {
            if (!needsFrame(&s)) continue;
            seed = seed * 1103515245u + 12345u;
            const AfMeasure m = { 1000u + (seed >> 16) % (100u + 60u * k), 200u };
            const int32_t dac = onMeasure(&s, m, true);
            if (dac >= 0) EXPECT_TRUE(dacInRange(kPad, static_cast<uint32_t>(dac)));
            EXPECT_TRUE(s.trailN <= kAfTrailMax);
        }
        EXPECT_EQ(s.phase, kAfIdle);
        EXPECT_EQ(s.pos, s.goal);
    }
}

static void testOnceAndExposure() {
    // Not before the exposure rests, and the exposure is only held during the search
    Sim sim;
    beginSearch(&sim.s, kDefaultRange, kAfOn, 0u);
    for (int i = 0; i < 100; ++i) sim.frame(false);
    EXPECT_EQ(sim.moves, 1);                // off the rest
    EXPECT_EQ(sim.lens, 40);
    EXPECT_EQ(sim.held, 0);
    sim.runUntil(kAfHold, 200u);
    EXPECT_TRUE(sim.held > 10u);
    EXPECT_TRUE(!holdsExposure(sim.s));

    // Once: one search, then the lens stays, whatever comes
    Sim once;
    once.focus = 300.0;
    beginSearch(&once.s, kDefaultRange, kAfOnce, 0u);
    once.runUntil(kAfIdle, 200u);
    EXPECT_EQ(once.s.mode, kAfOff);
    EXPECT_TRUE(once.s.focused && once.off() <= 6.0);
    const uint32_t moved = once.moves;
    once.focus = 80.0;
    once.run(300u);
    EXPECT_EQ(once.moves, moved);

    // Once more on a sharp picture: a look to both sides, no walk
    once.focus = 300.0;
    beginSearch(&once.s, kDefaultRange, kAfOnce, static_cast<uint16_t>(once.lens));
    once.count();
    once.runUntil(kAfIdle, 200u);
    EXPECT_TRUE(once.s.focused && once.off() <= 6.0);
    EXPECT_TRUE(once.worst <= 1.5 && once.moves <= 5u);
    EXPECT_EQ(once.s.already, 1);

    Sim off;
    beginSearch(&off.s, kDefaultRange, kAfOff, 0u);
    off.run(100u);
    EXPECT_EQ(off.moves, 0);
}

// ---- The motor on the bus ----
struct Transfer { uint8_t addr, reg, n, d[2]; };
struct Bus {
    std::vector<Transfer> sent;                          // also those without an answer
    uint8_t  rom[4] = { 0x02, 0xa5, 0x01, 0x8d };
    bool     romAnswers = true;
    int      reads = 0, failAt = -1, failFor = 1000;     // writes number failAt .. get no answer
    uint32_t waited = 0u;

    bool write(uint8_t addr, uint8_t reg, const uint8_t *d, uint32_t n) {
        const int at = static_cast<int>(sent.size());
        sent.push_back({ addr, reg, static_cast<uint8_t>(n), { d[0], n > 1u ? d[1] : uint8_t(0) } });
        return failAt < 0 || at < failAt || at >= failAt + failFor;
    }
    bool readEeprom(uint8_t addr, uint16_t reg, uint8_t *d, uint32_t n) {
        ++reads;
        EXPECT_TRUE(addr == 0x58 && reg == 0x71f && n == 4u);      // 0x5ca8: 0xb0 as 8-bit address; 0x5d52
        if (romAnswers) std::memcpy(d, rom, 4u);
        return romAnswers;
    }
    void delayUs(uint32_t us) { waited += us; }

    bool is(size_t i, uint8_t reg, uint8_t n, uint8_t a, uint8_t b = 0u) const {
        return i < sent.size() && sent[i].addr == 0x0c && sent[i].reg == reg && sent[i].n == n && sent[i].d[0] == a && sent[i].d[1] == b;
    }
};
static uint32_t park(Motor *m, Bus &bus) {
    uint32_t steps = 0u;
    while (motorPark(m, bus, steps)) if (++steps > 20u) break;
    return steps;
}

static void testMotorOnTheBus() {
    // Set up: calibration, then stock's five writes with 100 us after each. Once per supply, and the calibration once at all.
    Motor m = {};
    Bus bus;
    EXPECT_TRUE(motorOn(&m, bus));
    EXPECT_EQ(bus.sent.size(), 5);
    EXPECT_TRUE(bus.is(0, 2, 1, 1) && bus.is(1, 2, 1, 0) && bus.is(2, 2, 1, 2) && bus.is(3, 6, 1, 0x80) && bus.is(4, 7, 1, 0x79));
    EXPECT_EQ(bus.waited, 500);
    EXPECT_TRUE(m.on && m.range.calibrated && m.range.lo == 336 && m.range.hi == 744 && m.pos == 0);
    EXPECT_TRUE(motorOn(&m, bus));
    EXPECT_EQ(bus.sent.size(), 5);

    // A code outside the range is never sent
    for (uint32_t bad : { 0u, 335u, 745u, 1023u, 65536u + 400u }) EXPECT_TRUE(!motorMove(&m, bus, bad));
    EXPECT_EQ(bus.sent.size(), 5);
    EXPECT_EQ(m.refused, 5);
    EXPECT_TRUE(motorMove(&m, bus, 450u) && bus.is(5, 3, 2, 0x01, 0xc2));
    EXPECT_TRUE(m.pos == 450 && m.moves == 1);

    // Down: 336, then a quarter less each time: 252, 189, 142; then power-down, last of all
    EXPECT_EQ(park(&m, bus), 4);
    EXPECT_EQ(bus.sent.size(), 11);
    EXPECT_TRUE(bus.is(6, 3, 2, 1, 0x50) && bus.is(7, 3, 2, 0, 252) && bus.is(8, 3, 2, 0, 189) && bus.is(9, 3, 2, 0, 142));
    EXPECT_TRUE(bus.is(10, 2, 1, 1));
    EXPECT_TRUE(!m.on && m.pos == 0 && m.parkErr == 0);
    EXPECT_EQ(park(&m, bus), 0);
    EXPECT_TRUE(!motorMove(&m, bus, 450u));
    EXPECT_EQ(bus.sent.size(), 11);                      // nothing for a motor that is off

    // Again with the next stream; never moved: only power-down
    EXPECT_TRUE(motorOn(&m, bus));
    EXPECT_EQ(bus.reads, 1);
    EXPECT_EQ(park(&m, bus), 0);
    EXPECT_EQ(bus.sent.size(), 17);
    EXPECT_TRUE(bus.is(16, 2, 1, 1));

    // An EEPROM without an answer, or with nonsense: stock's range, and it is asked again the next time
    Motor n = {};
    Bus mute;
    mute.romAnswers = false;
    EXPECT_TRUE(motorOn(&n, mute));
    EXPECT_TRUE(n.calErr == 1 && n.range.lo == 40 && n.range.hi == 455 && !n.range.calibrated);
    (void)park(&n, mute);
    mute.romAnswers = true;
    EXPECT_TRUE(motorOn(&n, mute) && n.range.calibrated && mute.reads == 2);
    Motor e = {};
    Bus erased;
    std::memset(erased.rom, 0xff, 4u);
    EXPECT_TRUE(motorOn(&e, erased) && e.range.lo == 40 && e.range.hi == 455);
    (void)park(&e, erased);
    std::memcpy(erased.rom, bus.rom, 4u);
    EXPECT_TRUE(motorOn(&e, erased) && e.range.lo == 336 && e.range.hi == 744 && erased.reads == 2);
}

static void testMotorWithoutAnswer() {
    // At any write of the init: off again, with one more try to power it down, and no move or ramp later
    for (int at = 0; at < 5; ++at) {
        Motor m = {};
        Bus bus;
        bus.failAt = at;
        EXPECT_TRUE(!motorOn(&m, bus));
        EXPECT_EQ(bus.sent.size(), at + 2);
        EXPECT_TRUE(bus.is(static_cast<size_t>(at) + 1u, 2, 1, 1));
        EXPECT_TRUE(!m.on && m.initErr == 1);
        EXPECT_TRUE(!motorPark(&m, bus, 0u));
        EXPECT_EQ(bus.sent.size(), at + 2);
    }
    // In the middle of the ramp: no more steps, power-down is still tried, and it is over
    Motor m = {};
    Bus bus;
    EXPECT_TRUE(motorOn(&m, bus) && motorMove(&m, bus, 700u));
    bus.failAt = 7;
    EXPECT_EQ(park(&m, bus), 1);
    EXPECT_EQ(bus.sent.size(), 9);
    EXPECT_TRUE(bus.is(8, 2, 1, 1));
    EXPECT_TRUE(!m.on && m.parkErr == 2);
}

// ---- On, off, and a motor that fails while the camera runs ----
static AfMeasure curve(uint32_t at) { return { at < 336u ? 900u : 9000u - apart(at, 600u) * 30u, 200u }; }   // sharp at 600

static void testFocusOnAndOff() {
    // The setting is off: a stream sends nothing at all, neither at its start, nor for a frame, nor at its end
    Focus f = {};
    Bus bus;
    EXPECT_TRUE(!f.off);   // it is on without the setting
    f.off = true;
    EXPECT_TRUE(beginFocus(&f, bus, f.off ? kAfOff : kAfOn));
    EXPECT_TRUE(!focusRuns(f) && !holdsExposure(f.search) && !needsFrame(&f.search));
    EXPECT_EQ(park(&f.motor, bus), 0);
    EXPECT_TRUE(bus.sent.empty() && bus.reads == 0);

    // On: it finds the place, one write for each look at the most
    EXPECT_TRUE(beginFocus(&f, bus, kAfOn) && focusRuns(f));
    uint32_t held = 0u;
    for (uint32_t i = 0; i < 200u && f.search.phase != kAfHold; ++i) {
        if (holdsExposure(f.search)) ++held;
        if (!needsFrame(&f.search)) continue;
        const size_t was = bus.sent.size();
        EXPECT_TRUE(focusFrame(&f, bus, curve(f.motor.pos), true));
        EXPECT_TRUE(bus.sent.size() <= was + 1u);
        EXPECT_EQ(f.search.pos, f.motor.pos);
    }
    EXPECT_TRUE(f.search.focused && focusRuns(f) && held > 3u && apart(f.motor.pos, 600u) <= 6u);

    // Off in the middle of a search: the exposure is free at once
    EXPECT_TRUE(beginFocus(&f, bus, kAfOn));
    EXPECT_EQ(f.search.pos, f.motor.pos);                // from where the lens is
    for (uint32_t i = 0; i < 50u && !holdsExposure(f.search); ++i) if (needsFrame(&f.search)) (void)focusFrame(&f, bus, curve(f.motor.pos), true);
    EXPECT_TRUE(holdsExposure(f.search));
    const size_t sent = bus.sent.size();
    EXPECT_TRUE(beginFocus(&f, bus, kAfOff));
    EXPECT_TRUE(!focusRuns(f) && !holdsExposure(f.search) && !needsFrame(&f.search) && !f.search.focused);
    EXPECT_EQ(bus.sent.size(), sent);
    EXPECT_TRUE(f.motor.on);                             // so the driver lets it down
    EXPECT_EQ(park(&f.motor, bus), 4);

    // The supply has gone with the camera: a search that was not ended does not go on without a motor
    EXPECT_TRUE(beginFocus(&f, bus, kAfOn));
    (void)park(&f.motor, bus);
    EXPECT_TRUE(!focusRuns(f));

    // Once: then it is over by itself, and the result stays
    EXPECT_TRUE(beginFocus(&f, bus, kAfOnce));
    for (uint32_t i = 0; i < 200u && focusRuns(f); ++i) if (needsFrame(&f.search)) (void)focusFrame(&f, bus, curve(f.motor.pos), true);
    EXPECT_TRUE(!focusRuns(f) && f.search.focused && f.motor.on);
    EXPECT_TRUE(beginFocus(&f, bus, kAfOff) && !f.search.focused);
}

static void testMotorFailsWhileRunning() {
    // Not there at the start
    Focus f = {};
    Bus dead;
    dead.failAt = 0;
    EXPECT_TRUE(!beginFocus(&f, dead, kAfOn));
    EXPECT_TRUE(!focusRuns(f) && !holdsExposure(f.search));

    // Gone at any move of a search: autofocus ends at once, without another write, and the exposure is free
    for (int k = 0; k < 6; ++k) {
        Focus g = {};
        Bus bus;
        bus.failAt = 5 + k;
        EXPECT_TRUE(beginFocus(&g, bus, kAfOn));
        bool ok = true;
        for (uint32_t i = 0; i < 200u && ok; ++i) if (needsFrame(&g.search)) ok = focusFrame(&g, bus, curve(g.motor.pos), true);
        EXPECT_TRUE(!ok);
        EXPECT_EQ(bus.sent.size(), 6 + k);
        EXPECT_TRUE(!focusRuns(g) && !holdsExposure(g.search) && !g.search.focused && g.motor.moveErr == 1);
        EXPECT_TRUE(g.motor.on);                         // it is still let down when the camera stops
        EXPECT_EQ(g.motor.pos, k == 0 ? 0u : (static_cast<uint32_t>(bus.sent[bus.sent.size() - 2u].d[0]) << 8) | bus.sent[bus.sent.size() - 2u].d[1]);
        // On again in the same stream: the motor may have lost everything, so it is set up first
        Focus again = g;
        Bus back;
        EXPECT_TRUE(beginFocus(&again, back, kAfOn) && back.sent.size() == 5u && back.is(0, 2, 1, 1) && back.is(4, 7, 1, 0x79));
        EXPECT_TRUE(again.motor.on && again.motor.pos == 0 && again.search.pos == 0);
        // The next stream tries again
        (void)park(&g.motor, bus);
        bus.failAt = -1;
        EXPECT_TRUE(beginFocus(&g, bus, kAfOn) && focusRuns(g));
    }
}

// The turn of the stream thread with the driver's automatic exposure: it is looked at every 8th frame, and a change is in the
// second frame after it. Each time a search begins the picture must be as bright as that exposure wants it (42..70 of 255),
// also after the light has changed in the middle of the search before, when nobody has looked at the exposure for a while.
static void testExposureBeforeEachSearch() {
    for (double change : { 0.3, 0.5, 1.6, 3.0 }) for (uint32_t late = 0; late < 8u; ++late) {   // any frame of the climb
        Focus f = {};
        Bus bus;
        EXPECT_TRUE(beginFocus(&f, bus, kAfOn));
        uint32_t lines = 1000u, gain = 0x400u, begun = 0u, climbed = 0u;
        double light = 0.5, sensor[3] = { 1.0, 1.0, 1.0 };
        bool rests = false, changed = false;
        for (uint32_t n = 0, shown = 0; n < 500u && f.search.phase != kAfHold; ++n) {
            const uint32_t at = shown;                   // the frame was exposed where the lens stood before its last move
            shown = f.motor.pos;
            const double mean = 220.0 * light * sensor[0];
            const uint32_t mean8 = static_cast<uint32_t>(mean / 4.0);
            const bool held = holdsExposure(f.search), look = n % 8u == 7u;
            const FrameWork w = frameWork(&f, true, look, &rests);
            EXPECT_EQ(w.exposure, look && !held);
            bool moved = false;
            if (w.exposure) {
                moved = opd2515_cam::stepAutoExposure(&lines, &gain, 2132u, mean8);
                rests = !moved;
            }
            sensor[0] = sensor[1];
            sensor[1] = sensor[2];
            sensor[2] = lines * static_cast<double>(gain) / (1000.0 * 0x400);
            if (w.lens && !moved) {
                AfMeasure m = curve(at);
                m.mean = static_cast<uint32_t>(mean);
                const uint32_t was = f.search.sweeps;
                EXPECT_TRUE(focusFrame(&f, bus, m, rests));
                if (f.search.sweeps != was) {
                    ++begun;
                    EXPECT_TRUE(mean8 >= 42u && mean8 <= 70u);
                }
            }
            if (!changed && f.search.phase == kAfClimb && climbed++ == late) { light *= change; changed = true; }
        }
        EXPECT_TRUE(changed);
        EXPECT_EQ(begun, 2);
        EXPECT_EQ(f.search.disturbed, 1);
        EXPECT_TRUE(f.search.focused && apart(f.motor.pos, 600u) <= 6u);
    }
    // Off, or the front camera: the exposure is looked at as always, the lens never
    Focus f = {};
    Bus bus;
    bool rests = true;
    FrameWork w = frameWork(&f, true, true, &rests);
    EXPECT_TRUE(w.exposure && !w.lens && rests);
    EXPECT_TRUE(beginFocus(&f, bus, kAfOn));
    w = frameWork(&f, false, true, &rests);
    EXPECT_TRUE(w.exposure && !w.lens && rests);
    w = frameWork(&f, true, false, &rests);
    EXPECT_TRUE(!w.exposure && w.lens && rests);
}

static void testSharpnessRoi() {
    // 120x96 RAW10 frame (stride=160): sharp vertical stripes ONLY in top-left corner, flat elsewhere.
    const uint32_t W = 120u, H = 96u, stride = 160u;
    std::vector<uint8_t> frame(static_cast<size_t>(stride) * H, 0u);
    for (uint32_t y = 0u; y < H; ++y) {
        uint8_t *row = frame.data() + static_cast<size_t>(y) * stride;
        for (uint32_t g = 0u; g < (W >> 2); ++g) {
            const bool inCorner = (y < 36u && g < 12u);
            const uint8_t a = inCorner ? 180u : 120u;
            const uint8_t b = inCorner ? 60u  : 120u;
            row[g * 5u + 0u] = a;
            row[g * 5u + 1u] = a;
            row[g * 5u + 2u] = b;
            row[g * 5u + 3u] = b;
            row[g * 5u + 4u] = 0u;
        }
    }
    const AfMeasure mCorner = measureSharpnessRoi(frame.data(), W, H, stride, 64u, 15u, 15u);
    const AfMeasure mFlat   = measureSharpnessRoi(frame.data(), W, H, stride, 64u, 85u, 85u);
    EXPECT_TRUE(mCorner.sharp > 1000u);
    EXPECT_EQ(mFlat.sharp, 0u);
}

int main() {
    testMotorCommandsAreStock();
    testRange();
    testPark();
    testParse();
    testSharpness();
    testSharpnessRoi();
    testMotorOnTheBus();
    testMotorWithoutAnswer();
    testFocusOnAndOff();
    testMotorFailsWhileRunning();
    testExposureBeforeEachSearch();
    testFirstPlaceAndLongWay();
    testFindsFocus();
    testTurnsFromEveryPlace();
    testCalmOnTheWay();
    testSomebodyMoves();
    testNothingToFocusOn();
    testSceneChanges();
    testLightDuringTheSearch();
    testCurves();
    testTooLong();
    testEverySearchEnds();
    testOnceAndExposure();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_af_host_test: %d failure(s)\n", gFail);
        return 1;
    }
    std::printf("camera_af_host_test: ALL PASSED (motor, range, calibration, parking, sharpness, search, on and off)\n");
    return 0;
}
