// SPDX-License-Identifier: BSD-2-Clause-Patent
// The interference of whole lines of the touch panel (Opd2515TouchLine.h, used by hbpApplyMaskedCmr in Opd2515TouchHbp.h).
//
// The noise is the tablet's own: lines recorded on 2026-12-25 with `touch record`, nobody touching, a computer on the USB cable. Fingers and hands are
// laid over it by the test, so what must come out, how many contacts, where and how strong, is known from the picture and not from the code. The way
// without the shape (`touch cmr 2`) must fail on the same frames, or the test would prove nothing.
#undef NDEBUG
#include "Opd2515TouchHbp.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <vector>

using namespace opd2515_touch;

namespace {
constexpr uint32_t R = 32u, C = kLineCells, N = R * C;
constexpr int32_t kLines[][C] = {
    {-187, -217, -222, -226, -226, -228, -229, -225, -226, -233, -232, -230, -225, -232, -232, -232, -227, -221, -224, -222, -219, -214, -216, -205,
     -204, -198, -197, -192, -192, -184, -185, -174, -169, -166, -158, -152, -148, -140, -134, -126, -122, -113, -102, -95, -85, -75, -63, -41},
    {-127, -146, -152, -156, -155, -156, -161, -154, -157, -162, -162, -160, -159, -162, -162, -159, -157, -156, -159, -155, -153, -145, -150, -143,
     -141, -138, -133, -131, -136, -127, -128, -123, -114, -114, -113, -109, -101, -97, -88, -90, -80, -76, -69, -62, -56, -53, -42, -29},
    {-74, -84, -85, -88, -89, -86, -89, -87, -89, -90, -90, -90, -91, -89, -92, -92, -90, -93, -88, -87, -88, -83, -83, -84,
     -81, -78, -76, -77, -74, -71, -75, -70, -68, -64, -64, -61, -58, -56, -51, -49, -48, -46, -39, -32, -31, -25, -23, -13},
    {-33, -33, -35, -35, -35, -39, -35, -40, -38, -40, -36, -40, -39, -37, -38, -33, -35, -35, -36, -33, -35, -31, -31, -30,
     -32, -32, -30, -28, -33, -31, -27, -30, -26, -26, -22, -25, -24, -21, -23, -22, -18, -20, -18, -15, -14, -12, -12, -7},
    {0, -8, -6, -9, -7, -3, -4, -6, -8, -6, -6, -5, -6, -6, -4, -5, -6, -1, -5, -4, -3, -2, -7, -5,
     -4, -2, -5, -2, -6, -4, -5, -3, -8, -3, -5, -6, -6, -7, -5, -7, -5, -5, -7, -5, -5, -7, -3, -4},
    {15, 17, 19, 19, 20, 18, 19, 18, 19, 20, 16, 20, 17, 18, 18, 20, 22, 18, 20, 19, 17, 21, 20, 18,
     18, 19, 18, 19, 19, 19, 20, 16, 20, 17, 18, 19, 17, 17, 14, 19, 16, 16, 14, 13, 17, 15, 16, 8},
    {68, 77, 80, 78, 82, 78, 84, 78, 76, 76, 78, 78, 79, 79, 80, 82, 78, 74, 77, 78, 75, 75, 76, 73,
     69, 69, 68, 67, 66, 63, 64, 62, 59, 57, 56, 50, 52, 50, 47, 41, 40, 39, 35, 32, 28, 23, 20, 14},
    {102, 119, 121, 123, 125, 127, 126, 128, 127, 131, 131, 129, 125, 129, 130, 126, 124, 123, 126, 123, 125, 115, 122, 116,
     114, 112, 110, 108, 107, 102, 105, 99, 91, 91, 86, 85, 86, 79, 73, 66, 66, 59, 56, 51, 45, 39, 32, 20},
    {137, 155, 163, 166, 165, 163, 168, 164, 162, 167, 167, 167, 165, 168, 169, 167, 162, 158, 159, 159, 155, 154, 156, 146,
     144, 141, 136, 134, 135, 130, 131, 125, 119, 114, 109, 104, 98, 94, 90, 82, 75, 72, 64, 58, 55, 43, 36, 26},
};
constexpr uint32_t kRecorded = sizeof(kLines) / sizeof(kLines[0]);
constexpr uint32_t kStrongest = 8u;     // the cell where the interference is strongest
constexpr uint32_t kShape = 3u, kMiddle = 2u;       // HbpConfig::cmrMode with the shape and without
constexpr int32_t kNew = 120, kKnown = 84;           // so strong is a new contact at least, and one that is there already (defaultHbpConfig: thresh, hystNum)

std::mt19937 gRng;
// The same numbers with every library and compiler: one call a statement, or inside { }, where the order is fixed.
double real(double a, double b) { return a + (b - a) * (gRng() / 4294967296.0); }

// What fingers and hands do: how strong they are on each cell, 0 or more. The converter ends a little above a finger's 250.
struct Place { double r, c; };
Place place(double r0, double r1, double c0, double c1) { return Place{real(r0, r1), real(c0, c1)}; }
struct Picture {
    std::vector<double> s = std::vector<double>(N, 0.0);
    void add(uint32_t r, uint32_t c, double v) { double &x = s[r * C + c]; x = std::min(260.0, x + v); }
    void finger(Place at) {
        const double r = at.r, c = at.c;
        for (uint32_t i = 0; i < R; ++i) for (uint32_t k = 0; k < C; ++k) add(i, k, 250.0 * std::exp(-((i - r) * (i - r) + (k - c) * (k - c)) / (2 * 1.15 * 1.15)));
    }
    void palm(Place at) {
        const double r = at.r, c = at.c;
        for (uint32_t i = 0; i < R; ++i)
            for (uint32_t k = 0; k < C; ++k) add(i, k, 255.0 / (1 + std::exp((((i - r) * (i - r) + (k - c) * (k - c)) / (4.2 * 4.2) - 1) * 4)));
    }
    // Something flat with a soft rim: `rows` across the lines, `cells` along them.
    void flat(double r, double rows, double c, double cells, double strength) {
        auto rim = [](double x, double length) { const double d = x < 0 ? -x : x > length ? x - length : 0; return std::exp(-d * d / (2 * 0.8 * 0.8)); };
        for (uint32_t i = 0; i < R; ++i) for (uint32_t k = 0; k < C; ++k) add(i, k, strength * rim(i - r, rows) * rim(k - c, cells));
    }
    // A forearm or a hand: an ellipse of `rows` x `cells`, turned by `turn`, that fades within about `rim` cells at its edge.
    void arm(Place at, double rows, double cells, double turn, double strength, double rim) {
        for (uint32_t i = 0; i < R; ++i)
            for (uint32_t k = 0; k < C; ++k) {
                const double y = i - at.r, x = k - at.c, u = (y * std::cos(turn) + x * std::sin(turn)) / (rows / 2), v = (x * std::cos(turn) - y * std::sin(turn)) / (cells / 2);
                add(i, k, strength / (1 + std::exp((std::sqrt(u * u + v * v) - 1) * std::min(rows, cells) / 2 / rim)));
            }
    }
};

// A frame as the driver has it after the baseline is off: a touch lowers the numbers. `height`: how strong the interference is, 1 as recorded.
// `bend`: how much more or less than on this tablet it changes along the line. The recording has noisy and quiet blocks of 16 lines; here every block
// is noisy, and has each of the nine lines at least once, in an order that the panel can have: from the first to the last the strong ones change their
// direction at least twice. In the recording that is so in all 52 noisy blocks (three have two changes, the others three to nine).
std::vector<int32_t> frame(const Picture &p, double height, double bend = 1.0) {
    std::vector<int32_t> d(N);
    uint32_t order[kLineBlock] = {};
    for (uint32_t r = 0; r < R; ++r) {
        if (r % kLineBlock == 0u) {
            for (uint32_t i = 0; i < kLineBlock; ++i) order[i] = i < kRecorded ? i : gRng() % kRecorded;
            for (int changes = 0; changes < 2;) {
                for (uint32_t i = kLineBlock - 1u; i > 0u; --i) std::swap(order[i], order[gRng() % (i + 1u)]);
                changes = 0;
                int32_t last = 0;
                for (uint32_t o : order) {
                    const int32_t v = kLines[o][kStrongest];
                    if (std::abs(v) < 60) continue;
                    changes += last != 0 && (v < 0) != (last < 0);
                    last = v;
                }
            }
        }
        const int32_t *line = kLines[order[r % kLineBlock]];
        double mean = 0;
        for (uint32_t c = 0; c < C; ++c) mean += line[c] / 48.0;
        for (uint32_t c = 0; c < C; ++c) d[r * C + c] = static_cast<int32_t>(std::lround((mean + (line[c] - mean) * bend) * height - p.s[r * C + c] + real(-2, 2)));
    }
    return d;
}

struct Worst {
    int32_t beside = 0;         // the strongest cell without a touch, up or down
    int32_t least = 100;        // the least that is left of a touch where it is strong, in percent
};
void clean(HbpEngineState &st, std::vector<int32_t> &d, uint32_t mode) {
    st.cfg.cmrMode = mode;
    hbpApplyMaskedCmr(st, d.data(), R, C);
}
// A driver that has seen the interference before the hand came. Without that the lines beside the hand have to show it.
void start(HbpEngineState &st) {
    initHbpEngine(st);
    st.lineKnown = kLineKnown;
}
void look(const Picture &p, std::vector<int32_t> d, uint32_t mode, Worst &w) {
    std::unique_ptr<HbpEngineState> st(new HbpEngineState());
    start(*st);
    clean(*st, d, mode);
    for (uint32_t i = 0; i < N; ++i) {
        if (p.s[i] < 3) w.beside = std::max(w.beside, std::abs(d[i]));
        if (p.s[i] > 170) w.least = std::min(w.least, static_cast<int32_t>(std::lround(-100.0 * d[i] / p.s[i])));
    }
}

// The way of a frame through the driver to contacts, six frames long. Counts the frames with another number of contacts than fingers, or a contact
// that is not where its finger is.
uint32_t wrongFrames(const Picture &p, const std::vector<Place> &fingers, uint32_t mode, double height) {
    std::unique_ptr<HbpEngineState> st(new HbpEngineState());
    std::unique_ptr<HbpFrameOutput> out(new HbpFrameOutput());
    start(*st);
    uint32_t wrong = 0;
    for (uint32_t f = 0; f < 6u; ++f) {
        std::vector<int32_t> d = frame(p, height);
        clean(*st, d, mode);
        for (int32_t &v : d) v = -v;
        processHbpFrame(*st, d.data(), R, C, 1000u + 8u * f, *out);
        bool good = out->count == fingers.size();
        for (const Place &x : fingers) {
            double nearest = 1e9;
            for (uint32_t i = 0; i < out->count; ++i) nearest = std::min(nearest, std::hypot(out->xs[i] - x.r * 1679 / 31, out->ys[i] - x.c * 2519 / 47));
            good = good && nearest < 27.0;      // half a cell, 2 mm
        }
        wrong += !good;
    }
    return wrong;
}

// 1. Strength: what is left where nobody touches, and what is lost where somebody does.
void testStrength() {
    struct Scene { const char *name; int fingers; bool palm, sameLine; };
    const Scene scenes[] = {{"nobody", 0, false, false},       {"a finger", 1, false, false},   {"five fingers", 5, false, false},
                            {"five on one line", 5, false, true}, {"a palm", 0, true, false},    {"a palm and a finger", 1, true, false}};
    for (const Scene &s : scenes) {
        Worst now, before, still, stillBefore;
        gRng.seed(20261225u);
        for (int i = 0; i < 200; ++i) {
            Picture p;
            const double line = real(3, 28), from = real(3, 14);
            for (int k = 0; k < s.fingers; ++k) p.finger(s.sameLine ? Place{line + real(-0.5, 0.5), from + 7 * k} : place(1, 30, 1, 46));
            if (s.palm) p.palm(place(6, 25, 6, 41));
            const std::vector<int32_t> noisy = frame(p, 1.0), calm = frame(p, 0.0);
            look(p, noisy, kShape, now); look(p, noisy, kMiddle, before); look(p, calm, kShape, still); look(p, calm, kMiddle, stillBefore);
        }
        std::printf("%-20s beside a touch %3d (without the shape %3d), left of it %4d %% (%3d %%) | no interference: %2d (%2d), %4d %% (%3d %%)\n", s.name, now.beside,
                    before.beside, now.least, before.least, still.beside, stillBefore.beside, still.least, stillBefore.least);
        std::fflush(stdout);
        assert(now.beside < kKnown && now.least >= 75);
        assert(before.beside >= kNew);
        assert(still.beside < kKnown && still.least >= 75);     // and where there is no interference it makes none
    }
}

// 2. Contacts: as many as fingers, each where its finger is.
void testContacts() {
    struct Scene { const char *name; int kind; };
    const Scene scenes[] = {{"nobody", 0}, {"a finger", 1}, {"two close, along a line", 2}, {"two close, across", 3}, {"a palm and a finger", 4}, {"a palm", 5}};
    for (const Scene &s : scenes) {
        uint32_t now = 0, before = 0, still = 0;
        gRng.seed(515u);
        for (int i = 0; i < 150; ++i) {
            Picture p;
            std::vector<Place> f;
            const double r = real(4, 27), c = real(4, 43);
            if (s.kind >= 1 && s.kind <= 3) f.push_back({r, c});
            if (s.kind == 2) f.push_back({r, c > 24 ? c - 4 : c + 4});                  // 15 mm between their middles
            if (s.kind == 3) f.push_back({r > 16 ? r - 4 : r + 4, c});
            if (s.kind == 4) { p.palm(place(6, 25, 6.5, 6.5)); f.push_back({r, real(26, 43)}); }  // farther off than the 45 mm in which a palm hides its fragments
            if (s.kind == 5) p.palm(place(6, 25, 6, 41));
            for (const Place &x : f) p.finger(x);
            now += wrongFrames(p, f, kShape, 1.0); before += wrongFrames(p, f, kMiddle, 1.0); still += wrongFrames(p, f, kShape, 0.0);
        }
        std::printf("%-24s wrong frames of 900: %3u (without the shape %3u), no interference: %u\n", s.name, now, before, still);
        std::fflush(stdout);
        assert(now == 0 && still == 0);
        assert(before > 0);
    }
}

// 3. A finger, the edge of a hand or a whole hand that lies along the lines, up to 72 mm of the 182: it hides the interference where it lies.
void testLong() {
    for (double rows : {2.0, 5.0, 10.0})
        for (double height : {0.0, 0.3, 1.0}) {
            Worst now, before;
            gRng.seed(48u);
            for (int cells = 2; cells <= 19; ++cells)
                for (int i = 0; i < 40; ++i) {
                    Picture p;
                    const Place at = place(1, 30 - rows, 0, 47 - cells);
                    p.flat(at.r, rows, at.c, cells, real(180, 255));
                    const std::vector<int32_t> d = frame(p, height);
                    look(p, d, kShape, now); look(p, d, kMiddle, before);
                }
            std::printf("%2.0f lines x 2..19 cells, interference %.1f: beside it %3d (without the shape %3d), left of it %3d %% (%3d %%)\n", rows, height, now.beside,
                        before.beside, now.least, before.least);
            std::fflush(stdout);
            // Weak interference is above the noise on few lines, and a hand may hide what shows it: then it is the way before, which is good enough there.
            if (height == 0.3) assert(now.beside <= before.beside && now.beside < kKnown && now.least >= before.least);
            else assert(now.beside < kKnown && now.least >= (rows < 3 ? 80 : 70));     // 70 % of 180 is still more than a new contact needs
            assert(height < 1.0 || before.beside >= kNew);
        }
    // And through the whole driver: whatever it is taken for, finger or palm, it is there in every frame, and nothing is anywhere else.
    std::unique_ptr<HbpEngineState> st(new HbpEngineState());
    std::unique_ptr<HbpFrameOutput> out(new HbpFrameOutput());
    uint32_t lost[2] = {}, elsewhere[2] = {};
    gRng.seed(76u);
    for (int i = 0; i < 200; ++i) {
        Picture p;
        const double r = real(4, 26), cells = real(12, 19), c = real(1, 46 - cells);
        p.flat(r, 1.5, c, cells, real(200, 255));               // a finger, 45 to 72 mm of it
        for (uint32_t mode : {kMiddle, kShape}) {
            initHbpEngine(*st);
            for (uint32_t f = 0; f < 6u; ++f) {
                std::vector<int32_t> d = frame(p, 1.0);
                clean(*st, d, mode);
                for (int32_t &v : d) v = -v;
                processHbpFrame(*st, d.data(), R, C, 1000u + 8u * f, *out);
                bool there = false;
                for (const HbpTrackSlot &s : st->slots) {
                    if (!s.active) continue;
                    if (s.lastR > r - 2.5 && s.lastR < r + 4 && s.lastC > c - 2.5 && s.lastC < c + cells + 2.5) there = true; else ++elsewhere[mode - kMiddle];
                }
                lost[mode - kMiddle] += !there;
            }
        }
    }
    std::printf("a finger along a line, 1200 frames: lost %u (without the shape %u), somewhere else %u (%u)\n", lost[1], lost[0], elsewhere[1], elsewhere[0]);
    assert(lost[1] == 0 && elsewhere[1] == 0 && elsewhere[0] > 0);
}

// 4. A forearm that lies along the lines looks like the interference: strong first, then fading. Nobody has recorded one; so there are many kinds here.
int32_t falseTouch(const Picture &p, const std::vector<int32_t> &d) {      // the strongest signal of a touch where there is none
    int32_t worst = 0;
    for (uint32_t i = 0; i < N; ++i) if (p.s[i] < 8) worst = std::max(worst, -d[i]);
    return worst;
}
Picture armPicture(int kind) {      // 0: from the end with column 0, 1: from the other end, 2: anywhere
    Picture p;
    const double cells = real(18, 40), rows = real(3, 18), r = real(2, 29), over = real(-6, 1), turn = real(-0.2, 0.2), strength = real(60, 250), rim = real(0.4, 2.5);
    p.arm(Place{r, kind == 0 ? cells / 2 + over : kind == 1 ? 47 - cells / 2 - over : real(8, 40)}, rows, cells, turn, strength, rim);
    return p;
}
void testArm() {
    std::unique_ptr<HbpEngineState> st(new HbpEngineState());
    initHbpEngine(*st);
    // Without interference the shape is not used at all: number by number the result of the way before. So it cannot be worse there. That holds as well
    // right after the cable was pulled, while the shape still counts as proved.
    const char *names[] = {"an arm from the end with column 0", "an arm from the other end", "an arm anywhere", "a finger, and an area that reads the wrong way round",
                           "half of all lines a little, and a finger", "ten fingers", "two hands"};
    for (int kind = 0; kind < 7; ++kind) {
        int32_t strongest = 0;
        gRng.seed(1000u + static_cast<uint32_t>(kind));
        for (int i = 0; i < 1500; ++i) {
            Picture p = armPicture(kind < 3 ? kind : 2);
            if (kind == 3) {        // the baseline was taken while a hand lay there
                for (double &v : p.s) v = -v;
                p.finger(place(2, 29, 2, 45));
            } else if (kind > 3) {
                p = Picture();
                if (kind == 4) { for (uint32_t k = 0; k < N; ++k) p.s[k] = (k % C < 24u) == (i % 2 == 0) ? 60 : 0; p.finger(place(2, 29, 2, 45)); }
                if (kind == 5) for (int k = 0; k < 10; ++k) p.finger(place(0, 31, 0, 47));
                if (kind == 6)
                    for (int k = 0; k < 2; ++k) {
                        const Place at = place(0, 31, 0, 47), size = place(6, 20, 6, 20);
                        const double strength = real(60, 250);
                        p.arm(at, size.r, size.c, 0, strength, real(0.4, 2.0));
                    }
            }
            st->lineKnown = i % 2 == 0 ? kLineKnown : 0u;
            std::vector<int32_t> now = frame(p, 0.0), before = now;
            clean(*st, now, kShape); clean(*st, before, kMiddle);
            assert(now == before);
            strongest = std::max(strongest, falseTouch(p, now));
        }
        std::printf("no interference, %-52s the same as without the shape, 1500 pictures", names[kind]);
        if (kind < 3) std::printf(", a touch where nobody is: %d at most", strongest);
        std::printf("\n");
        assert(kind >= 3 || strongest < kNew);
    }
    assert(st->stats.noisyBlocks == 0);
    std::vector<int32_t> noisy = frame(Picture(), 1.0);
    clean(*st, noisy, kShape);
    assert(st->stats.noisyBlocks == R / kLineBlock);
    assert(st->lineKnown == kLineKnown);
    // With interference an arm hides a good part of it, and no way gets everything right. But this one makes far fewer false touches.
    for (int kind = 0; kind < 3; ++kind)
        for (double height : {0.3, 1.0}) {
            uint32_t now = 0, before = 0;
            gRng.seed(2000u + static_cast<uint32_t>(kind));
            for (int i = 0; i < 1500; ++i) {
                const Picture p = armPicture(kind);
                st->lineKnown = kLineKnown;
                std::vector<int32_t> a = frame(p, height), b = a;
                clean(*st, a, kShape); clean(*st, b, kMiddle);
                now += falseTouch(p, a) >= kNew; before += falseTouch(p, b) >= kNew;
            }
            std::printf("interference %.1f, %-34s pictures of 1500 with a touch where nobody is: %u (without the shape %u)\n", height, names[kind], now, before);
            assert(now <= before && (height < 1.0 || (now * 10 <= before && before > 100)));
        }
    // The same with such an area above or below an arm: one is up, the other down, and right after the cable was pulled that could pass for interference.
    // But each lies in one piece. A few pictures differ (an arm has uneven lines at its edge), none has a false touch more.
    {
        uint32_t made[2] = {}, differ = 0;
        gRng.seed(2004u);
        for (int i = 0; i < 3000; ++i) {
            Picture p, area;
            const double top = real(1, 6), rows = real(5, 8), cells = real(22, 38), strength = real(60, 250);
            const double block = i % 4 < 2 ? 0 : 16, armAt = i % 2 == 0 ? top : 15 - top, areaAt = 15 - armAt;
            p.arm(Place{block + armAt, cells / 2 - 3}, rows, cells, real(-0.1, 0.1), strength, real(0.4, 2.5));
            const Place size = place(4, 8, 10, 30);
            const double c = real(6, 40), lifted = real(60, 220);
            area.arm(Place{block + areaAt, c}, size.r, size.c, 0, lifted, real(0.4, 2.5));
            for (uint32_t k = 0; k < N; ++k) p.s[k] -= area.s[k];
            const std::vector<int32_t> raw = frame(p, 0.0);
            std::vector<int32_t> out[2] = {raw, raw};
            for (uint32_t old = 0; old < 2u; ++old) {
                st->lineKnown = kLineKnown;
                clean(*st, out[old], old ? kMiddle : kShape);
                made[old] += falseTouch(p, out[old]) >= kNew;
            }
            differ += out[0] != out[1];
        }
        std::printf("no interference, an arm and an area that reads the wrong way round in one block, 3000 pictures: %u differ, a touch where nobody is %u (without the shape %u)\n",
                    differ, made[0], made[1]);
        assert(differ <= 30 && made[0] <= made[1]);
    }
    // The baseline was taken while a hand lay there: that area reads the wrong way round, up instead of down, and may be half of a line. And a finger.
    // An area that is up and a hand beside it that is down look alike, and this way takes it for the hand. So it is the better one with strong
    // interference and a little the worse one with weak (without any the two are the same, see above).
    for (double height : {0.3, 1.0}) {
        uint32_t made[2] = {}, lost[2] = {};
        gRng.seed(2003u);
        for (int i = 0; i < 3000; ++i) {
            Picture p = armPicture(2);
            for (double &v : p.s) v = -v;
            const Place at = place(2, 29, 2, 45);
            p.finger(at);
            const uint32_t cell = static_cast<uint32_t>(std::lround(at.r)) * C + static_cast<uint32_t>(std::lround(at.c));
            const std::vector<int32_t> raw = frame(p, height);
            for (uint32_t old = 0; old < 2u; ++old) {
                std::vector<int32_t> d = raw;
                st->lineKnown = kLineKnown;
                clean(*st, d, old ? kMiddle : kShape);
                made[old] += falseTouch(p, d) >= kNew;
                if (p.s[cell] > 170) lost[old] += -d[cell] < kKnown;
            }
        }
        std::printf("interference %.1f, an area that reads the wrong way round, 3000 pictures: a touch where nobody is %u (without the shape %u), the finger lost %u (%u)\n",
                    height, made[0], made[1], lost[0], lost[1]);
        assert(lost[0] <= lost[1] && (height < 1.0 ? made[0] * 3 <= made[1] * 4 : made[0] < made[1]));
    }
}

// 5. Another tablet: its lines may bend less or more. And an offset without any bend, as the way before was made for.
void testOtherBend() {
    for (double bend : {0.0, 0.5, 0.8, 1.2, 1.5}) {
        Worst w, before;
        gRng.seed(7u);
        for (int i = 0; i < 200; ++i) {
            Picture p;
            for (int k = 0; k < i % 4; ++k) p.finger(place(1, 30, 1, 46));
            const std::vector<int32_t> d = frame(p, 1.0, bend);
            look(p, d, kShape, w); look(p, d, kMiddle, before);
        }
        std::printf("bend x %.1f: beside a touch %3d (without the shape %3d), left of it %3d %% (%3d %%)\n", bend, w.beside, before.beside, w.least, before.least);
        // With half as much again a strong line seems to come out on the other side and shows no direction. Then a block may be left to the median.
        if (bend < 1.5) assert(w.beside < kKnown / 2 && w.least >= 80);
        else assert(w.beside <= before.beside && w.least >= before.least);
        std::unique_ptr<HbpEngineState> st(new HbpEngineState());     // and such a panel proves its shape by itself
        initHbpEngine(*st);
        for (int i = 0; i < 20; ++i) { std::vector<int32_t> d = frame(Picture(), 1.0, bend); clean(*st, d, kShape); }
        assert((st->lineKnown > 0u) == (bend > 0.0));
    }
    // Quite another shape, turned round or with a hump in the middle: the lines do not follow the one that is known, so nothing changes.
    std::unique_ptr<HbpEngineState> st(new HbpEngineState());
    initHbpEngine(*st);
    gRng.seed(8u);
    for (int i = 0; i < 400; ++i) {
        Picture p;
        for (int k = 0; k < i % 4; ++k) p.finger(place(1, 30, 1, 46));
        std::vector<int32_t> a = frame(p, 0.0), b;
        for (uint32_t r = 0; r < R; ++r) {
            const double height = real(60, 200) * (r % 2u == 0u ? 1 : -1);
            for (uint32_t c = 0; c < C; ++c)
                a[r * C + c] += static_cast<int32_t>(std::lround(height * (i % 2 == 0 ? kLineShape[C - 1u - c] / 1024.0 : 1.3 * std::sin(3.14159 * c / 47.0))));
        }
        b = a;
        clean(*st, a, kShape); clean(*st, b, kMiddle);
        assert(a == b && st->lineKnown == 0u);
    }
}

// 6. Whatever a frame holds, the numbers stay sane: the ends of the range, one step in the middle, a hand over a whole line.
void testAnything() {
    std::unique_ptr<HbpEngineState> st(new HbpEngineState());
    std::vector<int32_t> d(N);
    gRng.seed(9u);
    for (int round = 0; round < 2000; ++round) {
        const int32_t big = round % 3 == 0 ? 65535 : 400;
        for (int32_t &v : d) v = static_cast<int32_t>(gRng() % static_cast<uint32_t>(2 * big + 1)) - big;
        if (round % 5 == 0) for (uint32_t i = 0; i < N; ++i) d[i] = i % C < 24u ? -big : big;
        initHbpEngine(*st);
        clean(*st, d, kShape);
        for (int32_t v : d) assert(std::abs(v) < 12 * 65536);
    }
    // A line that is covered whole goes to nothing, as before: no slope is made up.
    std::vector<int32_t> hand(N, 0);
    for (uint32_t c = 0; c < C; ++c) hand[10 * C + c] = -250;
    initHbpEngine(*st);
    clean(*st, hand, kShape);
    for (int32_t v : hand) assert(std::abs(v) <= 2);
    // 48 x 32: the lines are the columns there, and this way of reading stays as it was.
    std::vector<int32_t> a = frame(Picture(), 1.0), b = a;
    initHbpEngine(*st);
    st->cfg.cmrMode = kShape;
    hbpApplyMaskedCmr(*st, a.data(), 48u, 32u);
    st->cfg.cmrMode = kMiddle;
    hbpApplyMaskedCmr(*st, b.data(), 48u, 32u);
    assert(a == b);
}

// 7. The fit itself, on lines that are made from a known height and offset.
void testFit() {
    for (int32_t height : {-300, -57, 0, 30, 91, 240})
        for (int32_t offset : {-40, 0, 17})
            for (uint32_t hand : {0u, 14u}) {       // so many cells of it under a hand
                int32_t d[C], scratch[C];
                for (uint32_t c = 0; c < C; ++c)
                    d[c] = static_cast<int32_t>(std::lround(offset + height * kLineShape[c] / 1024.0)) - (c >= 20u && c < 20u + hand ? 230 : 0);
                LineFit f = {};
                assert(fitLine(d, scratch, f));
                assert(std::llabs(f.height - height * 65536ll) < 3 * 65536 && std::abs(f.offset - offset) <= 3);
                takeLine(d, f);
                for (uint32_t c = 0; c < C; ++c) assert(std::abs(d[c] + (c >= 20u && c < 20u + hand ? 230 : 0)) <= 3);
            }
    // The noise of the converter: two cells alone would be up to 11 counts wrong about the height of such a line, all of its cells together hardly 3.
    gRng.seed(6u);
    for (int i = 0; i < 300; ++i) {
        const double height = real(-200, 200);
        int32_t noisy[C], room[C];
        for (uint32_t c = 0; c < C; ++c) noisy[c] = static_cast<int32_t>(std::lround(height * kLineShape[c] / 1024.0 + real(-5, 5)));
        LineFit g = {};
        assert(fitLine(noisy, room, g));
        if (std::fabs(height) > 40) assert(std::fabs(g.height / 65536.0 - height) < 6);
    }
    // It fades towards the end and does not come out on the other side of nothing: 41 counts of offset are in the recording, 38 of them beyond nothing.
    int32_t scratch[C], d[kLineBlock * C];
    LineFit f[kLineBlock] = {};
    const auto line = [&](uint32_t r, int32_t height, int32_t offset) {
        for (uint32_t c = 0; c < C; ++c) d[r * C + c] = static_cast<int32_t>(std::lround(offset + height * kLineShape[c] / 1024.0));
    };
    for (int32_t height : {-250, -120, 120, 250})
        for (int32_t beyond : {0, 41, 80, 200}) {
            const int32_t end = static_cast<int32_t>(std::lround(height * kLineShape[C - 1u] / 1024.0));
            line(0, height, (height < 0 ? beyond : -beyond) - end);
            assert(fitLine(d, scratch, f[0]) == (beyond <= 41));
        }
    // A block shows interference when it lifts some lines and lowers others. The panel has it in all 16 lines or in none.
    const auto block = [&](std::vector<int32_t> heights) {
        for (uint32_t r = 0; r < kLineBlock; ++r) line(r, heights[r % heights.size()], 0);
        return fitBlock(d, kLineBlock, scratch, f);
    };
    constexpr BlockShows kNothing = BlockShows::kNothing, kBothWays = BlockShows::kBothWays, kProof = BlockShows::kShape;
    assert(block({60, 0, -60, 5}) == kProof && block({200, -30, -90, -150}) == kProof);
    assert(block({0}) == kNothing && block({-60, 0, -200, -90}) == kNothing && block({60, 0, 200, 90}) == kNothing && block({20, -20, 7}) == kNothing);
    // Lines 0 to 7 up and 8 to 15 down is an area beside an arm. Down, up and down again is interference.
    assert(block({90, 90, 90, 90, 90, 90, 90, 90, -90, -90, -90, -90, -90, -90, -90, -90}) == kNothing);
    assert(block({-90, -90, -90, -90, 0, 0, 90, 90, 90, 0, -90, -90, -90, -90, -90, -90}) == kProof);
    // Fingers may lie on the lines that prove the shape, a hand may not: what it leaves free fits other shapes too.
    for (uint32_t hand : {8u, 12u}) {
        for (uint32_t r = 0; r < kLineBlock; ++r) {
            line(r, r % 2u == 0u ? 90 : -90, 0);
            if (r % 2u == 0u) for (uint32_t c = 10; c < 10u + hand; ++c) d[r * C + c] -= 200;
        }
        assert(fitBlock(d, kLineBlock, scratch, f) == (hand == 8u ? kProof : kBothWays));
    }
    // Once proved, lines that go both ways are enough for ten seconds, and lines that do not are never.
    uint32_t known = 0;
    assert(!takeBlock(kBothWays, known) && known == 0 && takeBlock(kProof, known) && known == kLineKnown && takeBlock(kBothWays, known) && !takeBlock(kNothing, known));
    {
        std::unique_ptr<HbpEngineState> st(new HbpEngineState());
        initHbpEngine(*st);
        std::vector<int32_t> proof(N), hand;
        for (uint32_t r = 0; r < R; ++r) {
            line(0, r % 2u == 0u ? 90 : -90, 0);
            std::copy(d, d + C, proof.begin() + r * C);
        }
        hand = proof;
        for (uint32_t r = 0; r < R; ++r) for (uint32_t c = 10; c < 22u; ++c) hand[r * C + c] -= 200;
        const auto taken = [&](std::vector<int32_t> m) { const uint32_t n = st->stats.noisyBlocks; clean(*st, m, kShape); return st->stats.noisyBlocks - n; };
        assert(taken(hand) == 0 && taken(proof) == 2 && taken(hand) == 2);
        const std::vector<int32_t> quiet(N, 0);
        for (uint32_t i = 0; i < kLineKnown - 3u; ++i) taken(quiet);
        assert(taken(hand) == 2 && taken(hand) == 0);
        // A new baseline: everything from the start, the proof too.
        assert(taken(proof) == 2);
        resetHbpTracks(*st);
        assert(taken(hand) == 0);
    }
    // And it is asked block by block: lines 0 to 15 only down and 16 to 31 only up is none.
    std::vector<int32_t> a(N), b;
    for (uint32_t r = 0; r < R; ++r) {
        line(0, r < 16u ? -90 : 90, 0);
        std::copy(d, d + C, a.begin() + r * C);
    }
    b = a;
    std::unique_ptr<HbpEngineState> st(new HbpEngineState());
    initHbpEngine(*st);
    clean(*st, a, kShape); clean(*st, b, kMiddle);
    assert(a == b);
    // Enough cells, but all of one height of the shape, or less than a third of the line: nothing to tell a slope from.
    LineCells q = {};
    for (uint32_t c = 0; c < C; ++c) d[c] = c >= 4u && c < 20u ? 0 : 200;
    assert(!lineCells(d, LineFit{0, 0}, q) && q.points == 0);
    for (uint32_t c = 0; c < C; ++c) d[c] = c % 5u == 0u ? 0 : 200;
    assert(!lineCells(d, LineFit{0, 0}, q));
    for (uint32_t c = 0; c < C; ++c) d[c] = c % 3u == 0u && c > 0u ? 0 : 200;
    assert(!lineCells(d, LineFit{0, 0}, q));
    for (uint32_t c = 0; c < C; ++c) d[c] = c % 3u == 0u ? 0 : 200;
    assert(lineCells(d, LineFit{0, 0}, q) && q.n == 16);
    // An area that reads 110 too high over a part of a line. Over 18 cells it is not believed: interference has no such offset. Over 28 the line lies there.
    for (uint32_t cells : {18u, 28u}) {
        for (uint32_t c = 0; c < C; ++c) d[c] = c >= 10u && c < 10u + cells ? 110 + kLineShape[c] * 10 / 1024 : static_cast<int32_t>(c * 37u % 80u) - 60;
        assert(fitLine(d, scratch, f[0]) == (cells == 28u));
    }
}
}  // namespace

int main() {
    assert(defaultHbpConfig().cmrMode == kMiddle);
    testFit();
    testStrength();
    testContacts();
    testLong();
    testArm();
    testOtherBend();
    testAnything();
    std::puts("touch_line_host_test: OK");
    return 0;
}
