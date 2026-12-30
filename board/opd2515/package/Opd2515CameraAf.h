// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): focus motor of the rear camera and focus by contrast. No kernel dependency: the driver and
// tests/camera_af_host_test.cpp compile the same code.
//
// All numbers of the motor are from stock OPD2515_16.0.8.310(CN01): com.qti.sensormodule.ivymain.bin (file offsets below) and
// camera.qcom.core.so (CamX, virtual addresses). The files do not name the motor chip; address, registers and init have
// the shape of a DW9800W, so the names of the bits are from the public map of that family (Linux dw9719.c).
#ifndef OPD2515_CAMERA_AF_H
#define OPD2515_CAMERA_AF_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_cam_af {

// ---- Motor: 8-bit registers, on the rear sensor's I2C bus, supplied by L8B (1.8 V) and L14B (2.8 V) ----
constexpr uint8_t  kMotorAddr7       = 0x0cu;  // 0x6bd6: 0x18 as 8-bit address
constexpr uint8_t  kMotorRegControl  = 0x02u;  // bit 0 power-down, bit 1 ringing control
constexpr uint8_t  kMotorRegDac      = 0x03u;  // 0xbea4: 16-bit data, high byte first, not shifted
constexpr uint16_t kMotorDacMax      = 1023u;  // 0x6be8: 10 bits
constexpr uint32_t kMotorInitDelayUs = 100u;   // after each write of the init

struct MotorWrite { uint8_t reg; uint8_t val; };
constexpr MotorWrite kMotorInit[5] = {         // 0xbecc
    { 0x02u, 0x01u }, { 0x02u, 0x00u }, { 0x02u, 0x02u }, { 0x06u, 0x80u }, { 0x07u, 0x79u },
};
constexpr uint8_t kMotorPowerDown = 0x01u;     // register 0x02; the first write of the init

static inline void encodeDac(uint16_t dac, uint8_t out[2]) {
    out[0] = static_cast<uint8_t>(dac >> 8);
    out[1] = static_cast<uint8_t>(dac & 0xffu);
}

// ---- Range: a higher code moves the lens out, to near focus. At rest it is at the far end ----
struct AfRange {
    uint16_t lo;          // far end of the stock step table
    uint16_t hi;          // near end
    uint16_t inf;         // code for a far subject (5 m when calibrated)
    bool     calibrated;
};

// Without calibration: initialCode 40 (0x6c3e), 416 steps of 1 (0xbff8), so 40..455 (CamX 0xae07d8).
constexpr AfRange kDefaultRange = { 40u, 455u, 40u, false };

// ---- Calibration in the camera's EEPROM: 16-bit register address, high byte first (0x5ca8, 0x5d52) ----
constexpr uint8_t  kEepromAddr7    = 0x58u;
constexpr uint16_t kEepromAfOff    = 0x071fu;  // code at 100 mm, then code at 5 m (0x0721)
constexpr uint32_t kEepromAfBytes  = 4u;
constexpr int32_t  kMinCalSpan     = 64;       // not from stock: less than this between 5 m and 100 mm is not a calibration

// CamX CalibrateActuatorDriverData (0xae04f8): 22 % of the span beyond the far code, 24 % beyond the near code (0x5df2).
static inline bool rangeFromEeprom(const uint8_t raw[kEepromAfBytes], AfRange *out) {
    const int32_t macro = (static_cast<int32_t>(raw[0]) << 8) | raw[1];
    const int32_t inf   = (static_cast<int32_t>(raw[2]) << 8) | raw[3];
    if (macro > kMotorDacMax || inf == 0 || macro - inf < kMinCalSpan) return false;   // empty, or the wrong way round
    const int32_t span = macro - inf;
    int32_t lo = inf - (span * 22) / 100;
    int32_t hi = macro + (span * 24) / 100;
    if (lo < 0) lo = 0;
    if (hi > kMotorDacMax) hi = kMotorDacMax;
    out->lo = static_cast<uint16_t>(lo);
    out->hi = static_cast<uint16_t>(hi);
    out->inf = static_cast<uint16_t>(inf);
    out->calibrated = true;
    return true;
}

static inline bool dacInRange(const AfRange &r, uint32_t dac) { return dac >= r.lo && dac <= r.hi; }

// ---- Letting the lens down before the supply goes ----
// Stock only drops the supply for this module. This is CamX's ramp for modules without a rule of their own (0xade964):
// first to the far end, then a quarter of the code less each time, 4 steps of 10 ms.
constexpr uint32_t kParkSteps  = 4u;
constexpr uint32_t kParkStepMs = 10u;

static inline uint16_t nextParkDac(uint16_t cur, uint16_t lo) {
    if (cur > lo) return lo;
    return (cur < kParkSteps) ? 0u : static_cast<uint16_t>(cur - cur / kParkSteps);
}

// Decimal number of a console command: digits only, nothing after them, at most `max`.
static inline bool parseDac(const char *s, uint32_t max, uint32_t *out) {
    if (*s == '\0') return false;
    uint32_t v = 0u;
    for (; *s != '\0'; ++s) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        if (v > max) return false;
    }
    *out = v;
    return true;
}

// ---- Commands to the motor ----
// Bus: write(addr7, reg, data, len) and readEeprom(addr7, reg, data, len), false without an answer; delayUs(us).
struct Motor {
    bool     on;           // set up since the rear camera got its supply
    bool     lost;         // it did not take a move: set up again before the next search
    uint16_t pos;          // code sent last, 0 = at rest
    AfRange  range;
    uint8_t  cal[kEepromAfBytes];
    uint32_t moves, refused, calErr, initErr, moveErr, parkErr;
};

// The motor needs its supply for 10 ms before (0xb964). Without calibration it works in stock's default range.
template <class Bus>
static inline bool motorOn(Motor *m, Bus &bus) {
    if (m->on && !m->lost) return true;
    m->on = m->lost = false;
    m->pos = 0u;
    if (!m->range.calibrated) {      // no answer or nonsense: asked again with the next stream
        m->range = kDefaultRange;
        if (bus.readEeprom(kEepromAddr7, kEepromAfOff, m->cal, kEepromAfBytes)) (void)rangeFromEeprom(m->cal, &m->range);
        else m->calErr++;
    }
    for (const MotorWrite &w : kMotorInit) {
        if (!bus.write(kMotorAddr7, w.reg, &w.val, 1u)) {
            m->initErr++;
            (void)bus.write(kMotorAddr7, kMotorRegControl, &kMotorPowerDown, 1u);
            return false;
        }
        bus.delayUs(kMotorInitDelayUs);
    }
    m->on = true;
    return true;
}

// The only way to a new position.
template <class Bus>
static inline bool motorMove(Motor *m, Bus &bus, uint32_t dac) {
    if (!m->on || !dacInRange(m->range, dac)) { m->refused++; return false; }
    uint8_t b[2];
    encodeDac(static_cast<uint16_t>(dac), b);
    if (!bus.write(kMotorAddr7, kMotorRegDac, b, 2u)) { m->moveErr++; m->lost = true; return false; }
    m->pos = static_cast<uint16_t>(dac);
    m->moves++;
    return true;
}

// Call with step 0, 1, 2 .. every kParkStepMs until it returns false: then the motor is off and may lose its supply.
template <class Bus>
static inline bool motorPark(Motor *m, Bus &bus, uint32_t step) {
    if (!m->on) return false;
    if (step < kParkSteps && m->pos != 0u) {
        uint8_t b[2];
        const uint16_t next = nextParkDac(m->pos, m->range.lo);
        encodeDac(next, b);
        if (bus.write(kMotorAddr7, kMotorRegDac, b, 2u)) { m->pos = next; return true; }
        m->parkErr++;
    }
    if (!bus.write(kMotorAddr7, kMotorRegControl, &kMotorPowerDown, 1u)) m->parkErr++;
    m->pos = 0u;
    m->on = m->lost = false;
    return false;
}

// ---- Sharpness of the middle of a RAW10 frame ----
// Squared differences of green pixels 2 and 4 columns apart, in every 4th row of the middle ninth of the picture,
// divided by the square of the brightness, so that the same scene gives the same number in any light.
struct AfMeasure {
    uint32_t sharp;
    uint32_t mean;     // green above black, 10 bits
};

constexpr uint32_t kSharpMax = 40000000u;      // reached only next to black

static inline AfMeasure measureSharpnessRoi(const uint8_t *frame, uint32_t w, uint32_t h, uint32_t stride,
                                            uint32_t black, uint32_t cxPct, uint32_t cyPct) {
    AfMeasure m = { 0u, 0u };
    if (!frame || w < 24u || h < 12u) return m;
    if (cxPct > 100u) cxPct = 50u;
    if (cyPct > 100u) cyPct = 50u;
    const uint32_t winW = w / 3u;
    const uint32_t winH = h / 3u;
    const uint32_t halfW = winW / 2u;
    const uint32_t halfH = winH / 2u;
    const uint32_t cx = (w * cxPct) / 100u;
    const uint32_t cy = (h * cyPct) / 100u;
    const uint32_t x0 = (cx > halfW) ? ((cx + halfW <= w) ? (cx - halfW) : (w - winW)) : 0u;
    const uint32_t y0 = (cy > halfH) ? ((cy + halfH <= h) ? (cy - halfH) : (h - winH)) : 0u;
    const uint32_t x1 = (x0 + winW <= w) ? (x0 + winW) : w;
    const uint32_t y1 = (y0 + winH <= h) ? (y0 + winH) : h;
    const uint32_t g0 = x0 >> 2, g1 = x1 >> 2;
    if (g1 <= g0) return m;
    uint64_t edges = 0ULL, sum = 0ULL;
    uint32_t n = 0u;
    for (uint32_t y = y0 & ~1u; y < y1; y += 4u) {  // even rows: B Gb B Gb
        const uint8_t *p = frame + static_cast<uint64_t>(y) * stride + g0 * 5u;
        int32_t prev = -1;
        for (uint32_t g = g0; g < g1; ++g, p += 5u) {
            const int32_t a = (static_cast<int32_t>(p[1]) << 2) | ((p[4] >> 2) & 3);
            const int32_t b = (static_cast<int32_t>(p[3]) << 2) | ((p[4] >> 6) & 3);
            const int32_t two = a + b;
            edges += static_cast<uint64_t>((a - b) * (a - b));
            if (prev >= 0) edges += static_cast<uint64_t>((two - prev) * (two - prev)) >> 2;
            prev = two;
            sum += static_cast<uint64_t>(two);
            ++n;
        }
    }
    if (n == 0u) return m;
    const uint64_t mean = sum / (2ULL * n);
    if (mean <= black) return m;
    m.mean = static_cast<uint32_t>(mean) - black;
    const uint64_t q = (edges << 16) / (static_cast<uint64_t>(n) * m.mean * m.mean);
    m.sharp = (q > kSharpMax) ? kSharpMax : static_cast<uint32_t>(q);
    return m;
}

static inline AfMeasure measureSharpness(const uint8_t *frame, uint32_t w, uint32_t h, uint32_t stride,
                                         uint32_t black) {
    AfMeasure m = { 0u, 0u };
    if (!frame || w < 24u || h < 12u) return m;
    const uint32_t g0 = (w / 3u) >> 2, g1 = (w * 2u / 3u) >> 2;   // groups of 4 pixels in 5 bytes
    uint64_t edges = 0ULL, sum = 0ULL;
    uint32_t n = 0u;
    for (uint32_t y = (h / 3u) & ~1u; y < h * 2u / 3u; y += 4u) {  // even rows: B Gb B Gb
        const uint8_t *p = frame + static_cast<uint64_t>(y) * stride + g0 * 5u;
        int32_t prev = -1;
        for (uint32_t g = g0; g < g1; ++g, p += 5u) {
            const int32_t a = (static_cast<int32_t>(p[1]) << 2) | ((p[4] >> 2) & 3);
            const int32_t b = (static_cast<int32_t>(p[3]) << 2) | (p[4] >> 6);
            const int32_t two = a + b;
            edges += static_cast<uint64_t>((a - b) * (a - b));
            if (prev >= 0) edges += static_cast<uint64_t>((two - prev) * (two - prev)) >> 2;
            prev = two;
            sum += static_cast<uint64_t>(two);
            ++n;
        }
    }
    if (n == 0u) return m;
    const uint64_t mean = sum / (2ULL * n);
    if (mean <= black) return m;
    m.mean = static_cast<uint32_t>(mean) - black;
    const uint64_t q = (edges << 16) / (static_cast<uint64_t>(n) * m.mean * m.mean);
    m.sharp = (q > kSharpMax) ? kSharpMax : static_cast<uint32_t>(q);
    return m;
}

// ---- Search by contrast ----
// Contrast says only "better" or "worse" than before, so the lens has to move to know anything, and every move the wrong way
// can be seen. So the search starts where the lens is and never walks the whole range first:
//   trim   one small step to a side and one to the other, about one pixel of blur each. Both worse: this is the top, done.
//   climb  the way that got better, half a coarse step per frame without stopping, until the sharpness falls again
//   back   to the best place, then trim again
// If the first way was wrong it turns round once. Only a picture without a top anywhere is walked from end to end, and
// sends the lens to the code for a far subject. A change of the light or in front of the camera lets the lens stand where
// it is until the picture is steady; the search goes on from there. The third time it is given up, and tried again when the
// picture has been calm for a second, later each time that fails.
// Then either stop ("once") or watch: a new search needs a lasting change of the sharpness. If it finds the lens in the
// right place already, or nothing to focus on, the next one needs a longer lasting change, so that somebody moving about, or
// the light on a white wall, does not keep it busy. What it cannot see: another scene that is as sharp out of focus as the
// one before was in focus.
//
// Stock does not search: it knows side and distance from the phase pixels, which its sensor file lists for the unbinned modes
// only (0xc120, 0xc310). The driver uses the binned one. Taken over from stock is the way to a known place: 60 % of the rest
// each time (libAF.so 0x97468 with movePercentTable of libafCustomParam_Cam0.bin).
enum AfMode : uint8_t { kAfOff = 0u, kAfOn = 1u, kAfOnce = 2u };
enum AfPhase : uint8_t { kAfIdle = 0u, kAfSteady, kAfTrim, kAfClimb, kAfTurn, kAfBack, kAfAround, kAfFinal, kAfHold };

constexpr uint16_t kMotorFirstDac  = 450u;  // CameraHWConfiguration.config line 2177: position when the camera opens
constexpr uint32_t kMovePercent    = 60u;   // movePercentTable: the same for every distance
constexpr uint32_t kAfMinMean      = 16u;   // darker than this, noise decides
constexpr uint32_t kAfSteadyFrames = 2u;
constexpr uint32_t kAfSteadyWait   = 30u;   // frames to wait for a steady picture; somebody may never stand still
constexpr uint32_t kAfOnceWait     = 60u;   // frames "once" waits for light and exposure
constexpr uint32_t kAfHoldEvery    = 4u;    // look at every 4th frame while watching
constexpr uint32_t kAfChanged      = 4u;    // looks in a row that must differ, doubled after each search for nothing
constexpr uint32_t kAfKeptMax      = 3u;    // 4, 8, 16, 32 looks
constexpr uint32_t kAfCalm         = 8u;    // looks without a change until a search that was given up is tried again: 8, 16, 32, 64
constexpr uint32_t kAfTries        = 3u;    // disturbances, and climbs, in one search
constexpr uint32_t kAfSearchMax    = 90u;   // looks with the exposure held; then the best place so far
constexpr uint32_t kAfTrailMax     = 48u;

struct AfSample { uint32_t sharp; uint16_t pos; uint8_t phase; };

struct AfSearch {
    AfRange  range;
    uint8_t  mode, phase;
    uint8_t  skip;         // frames that were still exposed while the lens moved
    uint8_t  tick, count, waited, tries;
    uint8_t  side;         // trim: 0 the place itself, 1 first side, 2 other side
    uint8_t  better;       // trim: steps in a row that were better
    uint8_t  reach;        // trim: 1 small steps, 2 twice as far
    uint8_t  climbs, falling, kept;
    uint8_t  calm, fails;  // looks without a change since a search was given up; searches given up one after the other
    bool     givenUp;      // the latest search has no result
    uint32_t none;         // there was nothing to focus on, and that is how sharp it was: noise. 0: there was something
    bool     focused, up, turned, around;
    bool     unseen;       // this search has not moved the best place yet
    uint16_t pos, prev;    // code sent last, and the one before
    uint16_t goal;         // end of a long way
    uint16_t target;       // place to come back to
    uint16_t step, start, bestPos;
    uint16_t spent;        // frames looked at in this search
    uint32_t startMean;
    uint32_t last;         // latest sharpness
    uint32_t ref;          // sharpness at the end of the search
    uint32_t best, low;
    uint32_t sideUp, sideDown;              // trim: sharpness one step above and below, 0 beyond the range
    AfSample trail[kAfTrailMax];            // for the console
    uint8_t  trailN;
    uint32_t sweeps, found, already, turns, flat, disturbed, gaveUp;
};

static inline uint16_t firstDac(const AfRange &r) {
    const bool middle = kMotorFirstDac >= r.inf && kMotorFirstDac <= (static_cast<uint32_t>(r.inf) + r.hi) / 2u;
    return middle ? kMotorFirstDac : r.inf;
}

static inline void beginSearch(AfSearch *s, const AfRange &range, AfMode mode, uint16_t pos) {
    s->range = range;
    s->mode = mode;
    s->phase = (mode == kAfOff) ? kAfIdle : kAfSteady;
    s->step = static_cast<uint16_t>((range.hi - range.lo + 11u) / 12u);
    s->pos = s->prev = s->goal = pos;
    s->skip = s->tick = s->count = s->waited = s->tries = s->kept = s->calm = s->fails = 0u;
    s->givenUp = false;
    s->none = 0u;
    s->last = s->ref = 0u;
    s->focused = false;
    s->up = pos < (static_cast<uint32_t>(range.lo) + range.hi) / 2u;
}

static inline void endSearch(AfSearch *s) {
    s->mode = kAfOff;
    s->phase = kAfIdle;
    s->focused = false;
}

// The exposure must not change while two positions are compared.
static inline bool holdsExposure(const AfSearch &s) { return s.phase >= kAfTrim && s.phase <= kAfFinal; }

// Call for every frame; true: measure this one and call onMeasure().
static inline bool needsFrame(AfSearch *s) {
    if (s->mode == kAfOff || s->phase == kAfIdle) return false;
    if (s->skip != 0u) { s->skip--; return false; }
    if (s->phase == kAfHold) return (++s->tick % kAfHoldEvery) == 0u;
    return true;
}

static inline uint32_t trimStep(const AfSearch &s) { return (s.step / 3u > 2u) ? s.step / 3u : 2u; }
static inline uint32_t climbStep(const AfSearch &s) { return (s.step / 2u > 2u) ? s.step / 2u : 2u; }

namespace detail {

static inline int32_t send(AfSearch *s, uint32_t to) {
    s->prev = s->pos;
    s->pos = static_cast<uint16_t>(to);
    return static_cast<int32_t>(to);
}

// Frames of 2132 lines of 15.6 us, 1560 of them read out, exposure up to 2127 lines: the next frame is being exposed
// while the lens moves; the middle of the one after it starts at the earliest 17 ms after the end of the frame just
// measured, and the lens needs 7 ms.
static inline int32_t go(AfSearch *s, uint32_t to) {
    s->skip = 1u;
    s->goal = static_cast<uint16_t>(to);
    return send(s, to);
}

// A long way, stock's way: each frame 60 % of the rest, the last bit at once.
static inline int32_t travel(AfSearch *s) {
    const uint32_t rest = (s->goal > s->pos) ? s->goal - s->pos : s->pos - s->goal;
    if (rest <= trimStep(*s)) return go(s, s->goal);
    const uint32_t part = rest * kMovePercent / 100u;
    return send(s, (s->goal > s->pos) ? s->pos + part : s->pos - part);
}

static inline int32_t travelTo(AfSearch *s, uint32_t to, AfPhase phase) {
    s->phase = phase;
    s->up = to > s->pos;
    s->goal = static_cast<uint16_t>(to);
    return travel(s);
}

static inline void note(AfSearch *s, uint32_t pos, uint32_t sharp) {
    if (s->trailN >= kAfTrailMax) return;
    s->trail[s->trailN].pos = static_cast<uint16_t>(pos);
    s->trail[s->trailN].sharp = sharp;
    s->trail[s->trailN++].phase = s->phase;
}

static inline int32_t waitSteady(AfSearch *s) {
    s->phase = kAfSteady;
    s->count = s->waited = 0u;
    s->last = 0u;
    return -1;
}

static inline int32_t rest(AfSearch *s, uint32_t sharp) {
    s->ref = sharp;
    s->count = s->tick = 0u;
    s->phase = kAfHold;
    if (s->mode == kAfOnce) { s->mode = kAfOff; s->phase = kAfIdle; }
    return -1;
}

static inline int32_t goFar(AfSearch *s) {
    s->flat++;
    if (s->kept < kAfKeptMax) s->kept++;
    s->focused = false;
    s->ref = 0u;
    return travelTo(s, s->range.inf, kAfFinal);
}

// On an even area the sharpness is noise. It goes with the square of the light, and the automatic exposure lets the light
// change by 1.7 (42..70), also during a search, which then looks like a top: less than 4 times as much need not be a subject.
static inline bool beyondNoise(const AfSearch &s, uint32_t sharp) { return sharp > s.none * 4ULL; }

static inline void giveUp(AfSearch *s) {
    s->focused = false;
    s->givenUp = true;
    s->calm = 0u;
    if (s->fails < kAfKeptMax + 1u) s->fails++;
}

// Someone switched the light, or a hand came in: the samples cannot be compared.
static inline bool lightChanged(const AfSearch &s, uint32_t mean) {
    return mean * 10u < s.startMean * 7u || mean * 7u > s.startMean * 10u;
}

static inline int32_t again(AfSearch *s, uint32_t sharp) {
    s->disturbed++;
    if (++s->tries < kAfTries) return waitSteady(s);
    giveUp(s);
    return rest(s, sharp);
}

static inline void beginTrim(AfSearch *s) {
    s->phase = kAfTrim;
    s->side = s->better = 0u;
    s->reach = 1u;
    s->sideUp = s->sideDown = 0u;
}

// To the place one small step to the side, if there is one.
static inline int32_t tryBeside(AfSearch *s, bool up) {
    const uint32_t d = trimStep(*s) * s->reach, c = s->bestPos;
    if (up ? (c + d > s->range.hi) : (c < s->range.lo + d)) return -1;
    return go(s, up ? c + d : c - d);
}

// One step of the climb, not beyond the end of the range.
static inline int32_t climbOn(AfSearch *s) {
    const uint32_t d = climbStep(*s);
    if (s->up) return send(s, (s->pos + d < s->range.hi) ? s->pos + d : s->range.hi);
    return send(s, (s->pos > s->range.lo + d) ? s->pos - d : s->range.lo);
}

static inline int32_t climb(AfSearch *s, bool up) {
    s->phase = kAfClimb;
    s->climbs++;
    s->up = up;
    s->start = s->pos;
    s->falling = 0u;
    return climbOn(s);
}

// Both sides are known. The top of the curve through the three points, at most half a step away.
static inline int32_t settle(AfSearch *s) {
    const int64_t c = s->best, a = s->sideUp, b = s->sideDown;
    const int64_t d = trimStep(*s) * s->reach;
    const int64_t bend = 2 * c - a - b;
    int64_t off = (a != 0 && b != 0 && bend > 0) ? (a - b) * d / (2 * bend) : 0;
    if (off > d / 2) off = d / 2;
    if (off < -d / 2) off = -d / 2;
    int64_t to = static_cast<int64_t>(s->bestPos) + off;
    if (to < s->range.lo) to = s->range.lo;
    if (to > s->range.hi) to = s->range.hi;
    s->ref = s->best;
    s->around = false;
    s->phase = kAfFinal;
    return go(s, static_cast<uint32_t>(to));
}

static inline int32_t onTrim(AfSearch *s, uint32_t sharp) {
    const bool first = s->side == 0u;
    if (first) {
        s->best = sharp;
        s->bestPos = s->pos;
        s->side = 1u;
    } else {
        const bool up = s->pos > s->bestPos;
        if (sharp * 100ULL > s->best * 103ULL) {
            (up ? s->sideDown : s->sideUp) = s->best;     // the place before is the worse side of this one
            (up ? s->sideUp : s->sideDown) = 0u;
            s->best = sharp;
            s->bestPos = s->pos;
            s->unseen = false;
            s->up = up;
            s->side = 2u;
            if ((++s->better >= 2u || s->reach > 1u) && s->climbs < kAfTries) return climb(s, up);
            const int32_t next = tryBeside(s, up);
            return (next >= 0) ? next : settle(s);
        }
        (up ? s->sideUp : s->sideDown) = sharp;
        s->side++;
    }
    for (;;) {
        // First on, the way the lens came, then the other side: so it comes to its place from the side it was measured from.
        for (; s->side <= 2u; s->side++) {
            const int32_t next = tryBeside(s, (s->side == 1u) ? s->up : !s->up);
            if (next >= 0) return next;
        }
        // Behind a climb the top is proven. Without one it must fall clearly to both sides: far from the focus the small steps
        // change hardly anything, and noise looks like a top. Twice as far says more; if that is not clear either, climb.
        const uint64_t most = (s->sideUp > s->sideDown) ? s->sideUp : s->sideDown;
        if (s->climbs != 0u || most * 100ULL < s->best * 87ULL) return settle(s);
        if (s->reach > 1u) break;
        s->reach = 2u;
        s->side = 1u;
    }
    return climb(s, s->sideUp >= s->sideDown);
}

static inline int32_t onClimb(AfSearch *s, uint32_t sharp) {
    // The frame was exposed partly before and partly after the last step.
    const uint32_t at = (static_cast<uint32_t>(s->pos) + s->prev) / 2u;
    note(s, at, sharp);
    if (sharp < s->low) s->low = sharp;
    if (sharp > s->best) {
        s->best = sharp;
        s->bestPos = static_cast<uint16_t>(at);
        s->unseen = false;
        s->falling = 0u;
    } else {
        s->falling = (sharp * 10ULL < s->best * 9ULL) ? static_cast<uint8_t>(s->falling + 1u) : 0u;
    }
    const bool clear = s->best * 4ULL >= s->low * 5ULL && s->best != 0u;
    const bool past  = clear && (sharp * 4ULL < s->best * 3ULL || s->falling >= 2u);
    const uint16_t end = s->up ? s->range.hi : s->range.lo;
    if (!past && (s->pos != end || s->prev != end)) return climbOn(s);

    // The best place is where the climb began, or there is none: the other way, once.
    const uint32_t d = trimStep(*s);
    const uint32_t way = (s->bestPos > s->start) ? s->bestPos - s->start : s->start - s->bestPos;
    const bool room = s->up ? (s->start > s->range.lo + d) : (s->start + d < s->range.hi);
    if ((way <= d || !clear) && !s->turned && room) {
        s->turned = true;
        s->turns++;
        const bool other = !s->up;
        const int32_t next = travelTo(s, s->start, kAfTurn);
        s->up = other;      // travelTo cannot tell when the climb began at the very end of the range: the lens is there already
        return next;
    }
    if (!clear) return goFar(s);
    return travelTo(s, s->bestPos, kAfBack);
}

} // namespace detail

// One measured frame. Returns the code to send to the motor, or -1.
static inline int32_t onMeasure(AfSearch *s, const AfMeasure &m, bool exposureSteady) {
    using namespace detail;
    const uint32_t before = s->last;
    s->last = m.sharp;

    if (holdsExposure(*s)) {
        if (lightChanged(*s, m.mean)) return again(s, m.sharp);
        if (s->pos != s->goal && s->phase != kAfClimb && s->phase != kAfTrim) return travel(s);
        if (++s->spent > kAfSearchMax && s->phase != kAfFinal) {
            giveUp(s);
            s->ref = 0u;
            return travelTo(s, s->bestPos, kAfFinal);
        }
    }

    switch (s->phase) {
    case kAfSteady: {
        if (s->pos < s->range.lo) return go(s, firstDac(s->range));     // at rest since the camera opened
        const bool dark = m.mean < kAfMinMean;
        const uint32_t diff = (m.sharp > before) ? m.sharp - before : before - m.sharp;
        const bool same = before != 0u && diff * 100ULL <= before * 15ULL;
        s->count = (exposureSteady && same && !dark) ? static_cast<uint8_t>(s->count + 1u) : 0u;
        if (s->waited < 255u) s->waited++;
        const bool late = s->mode == kAfOnce && s->waited >= kAfOnceWait;
        if (late && dark) {
            s->gaveUp++;
            return rest(s, m.sharp);
        }
        const bool restless = exposureSteady && !dark && s->waited >= kAfSteadyWait;
        if (s->count < kAfSteadyFrames && !late && !restless) return -1;
        s->sweeps++;
        s->startMean = m.mean;
        s->low = m.sharp;
        s->climbs = s->trailN = 0u;
        s->turned = false;
        s->unseen = true;
        s->givenUp = false;
        s->spent = 0u;
        s->goal = s->pos;
        beginTrim(s);
        note(s, s->pos, m.sharp);
        return onTrim(s, m.sharp);
    }
    case kAfTrim:
        note(s, s->pos, m.sharp);
        if (m.sharp < s->low) s->low = m.sharp;
        return onTrim(s, m.sharp);
    case kAfClimb:
        return onClimb(s, m.sharp);
    case kAfTurn:
        s->start = s->pos;
        s->phase = kAfClimb;
        s->falling = 0u;
        return climbOn(s);
    case kAfBack:
        beginTrim(s);
        note(s, s->pos, m.sharp);
        return onTrim(s, m.sharp);
    case kAfAround:
        s->phase = kAfFinal;
        return go(s, s->target);
    case kAfFinal:
        note(s, s->pos, m.sharp);
        if (s->ref != 0u) {
            if (m.sharp * 10ULL < s->ref * 6ULL) return again(s, m.sharp);   // not what the search promised: the scene moved
            if (m.sharp * 100ULL < s->ref * 92ULL && !s->around) {
                // The lens does not stop at the same place from both sides, and it came from the other one: pass it, come back.
                s->around = true;
                s->phase = kAfAround;
                s->target = s->pos;
                const uint32_t d = trimStep(*s);
                const uint32_t to = (s->pos > s->prev) ? s->pos + d : (s->pos > d ? s->pos - d : 0u);
                return go(s, to < s->range.lo ? s->range.lo : to > s->range.hi ? s->range.hi : to);
            }
            const bool noise = s->none != 0u && !beyondNoise(*s, m.sharp);
            s->focused = !noise;
            s->fails = 0u;
            s->found++;
            if (!noise) s->none = 0u;
            if (s->unseen) s->already++;
            if (!s->unseen && !noise) s->kept = 0u;
            else if (s->kept < kAfKeptMax) s->kept++;
        } else if (!s->givenUp) {
            s->none = m.sharp + 1u;
        }
        return rest(s, m.sharp);
    case kAfHold: {
        if (m.mean < kAfMinMean) return -1;
        const uint64_t now = m.sharp, ref = s->ref;
        if (s->givenUp) {
            const uint64_t diff = (m.sharp > before) ? m.sharp - before : before - m.sharp;
            s->calm = (diff * 100ULL <= before * 15ULL) ? static_cast<uint8_t>(s->calm + 1u) : 0u;
            if (s->calm < (kAfCalm << (s->fails - 1u))) return -1;
            s->tries = 0u;
            return waitSteady(s);
        }
        if (now * 100ULL < ref * 77ULL || now * 77ULL > ref * 100ULL) { if (s->count < 255u) s->count++; }
        else if (now * 100ULL >= ref * 85ULL && now * 85ULL <= ref * 100ULL) s->count = 0u;
        const bool much = now * 10ULL < ref * 4ULL || (s->none != 0u && beyondNoise(*s, m.sharp));
        if (s->count < (much ? kAfChanged : kAfChanged << s->kept)) return -1;
        s->tries = 0u;
        return waitSteady(s);
    }
    default:
        return -1;
    }
}

// ---- What the driver keeps, and what it does with it ----
struct Focus {
    bool     off;          // the setting camera.af is 0; else every stream of the rear camera begins with a search
    Motor    motor;
    AfSearch search;
};

static inline bool focusRuns(const Focus &f) { return f.motor.on && f.search.mode != kAfOff; }

// For a stream of the rear camera, at its start or later. Off sends nothing. False: no answer from the motor, no autofocus.
template <class Bus>
static inline bool beginFocus(Focus *f, Bus &bus, AfMode mode) {
    endSearch(&f->search);
    if (mode == kAfOff) return true;
    if (!motorOn(&f->motor, bus)) return false;
    beginSearch(&f->search, f->motor.range, mode, f->motor.pos);
    return true;
}

// What the stream thread does with a frame. A search holds the exposure. `rests`: the exposure was looked at, left alone, and
// not held since; after a search somebody has to look at it first.
struct FrameWork { bool exposure, lens; };
static inline FrameWork frameWork(Focus *f, bool rear, bool exposureDue, bool *rests) {
    const bool runs = rear && focusRuns(*f);
    const bool held = runs && holdsExposure(f->search);
    if (held) *rests = false;
    return { exposureDue && !held, runs && needsFrame(&f->search) };
}

// One measured frame, at most one move. False: the motor did not take it. Autofocus ends then and the lens stays where it is.
template <class Bus>
static inline bool focusFrame(Focus *f, Bus &bus, const AfMeasure &m, bool exposureRests) {
    const int32_t dac = onMeasure(&f->search, m, exposureRests);
    if (dac < 0 || motorMove(&f->motor, bus, static_cast<uint32_t>(dac))) return true;
    endSearch(&f->search);
    return false;
}

} // namespace opd2515_cam_af

#endif // OPD2515_CAMERA_AF_H
