// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency protocol & state-machine core for OPD2515 Workstream 2:
//   - A7:   PMK8550 Hardware RTC (PPID 0x061) + SDAM@7100 offset cell guard
//   - A3.3: 80% Charge Limit hysteresis controller (SOCCP OUTPUT_SUSPEND prop=70)
//   - A2.3: Under-OLED tcs3720 auto-brightness curve + hysteresis + smoothing
//   - A2.4: bu52053nvx Hall magnetic cover open/close state machine
//
// Shared directly between kernel drivers and tests/aux_host_test.cpp (Gate C).

#ifndef OPD2515_AUX_PROTO_H
#define OPD2515_AUX_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_aux {

// ---- A7: PMK8550 Hardware RTC (PPID 0x061) & SDAM@7100@0xbc Cell Guard ----
constexpr uint32_t kRtcPpid         = 0x061u;
constexpr uint32_t kSdamPpid        = 0x071u;
constexpr uint8_t  kRtcRegCtrl      = 0x46u;
constexpr uint8_t  kRtcCtrlEnable   = 0x80u;
constexpr uint8_t  kRtcRegReadData  = 0x48u; // 4B LE seconds
constexpr uint8_t  kSdamRtcOffCell  = 0xbcu; // 4B LE offset (unclaimed in OPD2515 live.dts)
constexpr uint64_t kRtcMinValidUnix = 1704067200ULL; // 2024-01-01T00:00:00Z
constexpr uint64_t kRtcMaxValidUnix = 2524608000ULL; // 2050-01-01T00:00:00Z

enum RtcCellState : uint8_t {
    kRtcCellEmpty   = 0,
    kRtcCellValid   = 1,
    kRtcCellForeign = 2,
};

static inline bool rtcDualReadStable(uint32_t prevSec, uint32_t nextSec) {
    return (nextSec - prevSec) <= 1u;
}

static inline RtcCellState rtcClassifyCell(uint32_t cellVal, uint32_t rtcSec,
                                           uint64_t minUnix = kRtcMinValidUnix,
                                           uint64_t maxUnix = kRtcMaxValidUnix) {
    if (cellVal == 0u) return kRtcCellEmpty;
    const uint64_t unixSec = static_cast<uint64_t>(rtcSec) + static_cast<uint64_t>(cellVal);
    if (unixSec >= minUnix && unixSec <= maxUnix) return kRtcCellValid;
    return kRtcCellForeign;
}

static inline bool rtcComputeWallSeconds(uint32_t rtcSec, uint32_t cellVal, uint64_t *outUnix) {
    if (!outUnix) return false;
    if (rtcClassifyCell(cellVal, rtcSec) != kRtcCellValid) return false;
    *outUnix = static_cast<uint64_t>(rtcSec) + static_cast<uint64_t>(cellVal);
    return true;
}

static inline bool rtcComputeNewCell(uint32_t rtcSec, uint64_t targetUnix,
                                     uint32_t existingCell, uint32_t *outCell) {
    if (!outCell) return false;
    if (targetUnix < kRtcMinValidUnix || targetUnix > kRtcMaxValidUnix) return false;
    if (targetUnix <= static_cast<uint64_t>(rtcSec)) return false;
    const uint64_t diff = targetUnix - static_cast<uint64_t>(rtcSec);
    if (diff == 0ULL || diff > 0xffffffffULL) return false;
    // Never overwrite a foreign/unrecognized non-zero cell in SDAM!
    const RtcCellState st = rtcClassifyCell(existingCell, rtcSec);
    if (st == kRtcCellForeign) return false;
    *outCell = static_cast<uint32_t>(diff);
    return true;
}

// Calendar floor from __DATE__ ("Mmm dd yyyy", English month names in every host locale),
// less one day because the date is local to the build host.
static constexpr uint64_t rtcParseCompileDateFloor(const char *d) {
    if (!d) return kRtcMinValidUnix;
    for (unsigned i = 0u; i < 11u; ++i) {
        if (d[i] == '\0') return kRtcMinValidUnix;
    }
    if (d[11] != '\0' || d[3] != ' ' || d[6] != ' ') return kRtcMinValidUnix;
    const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    unsigned month = 12u;
    for (unsigned i = 0u; i < 12u; ++i) {
        if (d[0] == months[3u * i] && d[1] == months[3u * i + 1u] && d[2] == months[3u * i + 2u]) month = i;
    }
    const unsigned tens = (d[4] == ' ') ? 0u : static_cast<unsigned>(d[4] - '0');
    const unsigned ones = static_cast<unsigned>(d[5] - '0');
    unsigned year = 0u;
    for (unsigned i = 7u; i < 11u; ++i) {
        const unsigned v = static_cast<unsigned>(d[i] - '0');
        if (v > 9u) return kRtcMinValidUnix;
        year = year * 10u + v;
    }
    // The year bound also stops SOURCE_DATE_EPOCH=0 from underflowing below.
    if (month > 11u || tens > 3u || ones > 9u || year < 2024u || year > 2049u) return kRtcMinValidUnix;
    const unsigned day = tens * 10u + ones;
    if (day < 1u || day > 31u) return kRtcMinValidUnix;
    const uint64_t y = (month < 2u) ? year - 1u : year;
    const uint64_t m = (month < 2u) ? month + 10u : month - 2u;
    const uint64_t days = 365u * y + y / 4u - y / 100u + y / 400u + (153u * m + 2u) / 5u + day - 1u - 719468u;
    const uint64_t floorSec = (days - 1u) * 86400u;
    return (floorSec < kRtcMinValidUnix) ? kRtcMinValidUnix : floorSec;
}

enum RtcWallSource : uint8_t {
    kRtcWallHardware      = 0,
    kRtcWallFloorReadFail = 1, // probe or SPMI read failed
    kRtcWallFloorBadCell  = 2, // SDAM cell empty or foreign
    kRtcWallFloorStale    = 3, // valid cell, but earlier than this build
};

static inline RtcWallSource rtcResolveWallSeconds(bool hwReadOk, uint32_t rtcSec, uint32_t cellVal,
                                                  uint64_t floorSec, uint64_t &outWall) {
    outWall = floorSec;
    if (!hwReadOk) return kRtcWallFloorReadFail;
    uint64_t wall = 0ULL;
    if (!rtcComputeWallSeconds(rtcSec, cellVal, &wall)) return kRtcWallFloorBadCell;
    if (wall < floorSec) return kRtcWallFloorStale;
    outWall = wall;
    return kRtcWallHardware;
}

// ---- A3.3: 80% Charge Limit Hysteresis (SOCCP OUTPUT_SUSPEND prop=70) ----
constexpr uint32_t kSoccpPropOutputSuspend = 70u; // 0x46: val=0 pause charge, val=1 resume charge
constexpr uint32_t kChgLimitMinPct         = 60u;
constexpr uint32_t kChgLimitMaxPct         = 100u;
constexpr uint32_t kChgLimitHystPct        = 5u;
constexpr uint32_t kChgAlwaysBelowPct      = 20u;   // an empty battery is charged, whatever was chosen

struct ChargeLimitState {
    bool     enabled;
    uint8_t  limitPct;      // e.g. 80
    bool     paused;        // true => prop=70 set to 0 (charging paused, USB still powers system)
    uint32_t pauseCount;
    uint32_t resumeCount;
    bool     bypass;        // the user's "run from the charger": paused at any charge, not only at the limit
    uint8_t  gapPct;        // charging starts again so far below the limit; 0 = kChgLimitHystPct
    bool     raised;        // the limit has just gone up: charge to the new one at once, the gap is for the hold at one limit
};

// Two may ask for a limit: the user's own setting (kern.opd2515.charge_limit: the app and its control centre; the console, opd-chglimit) and macOS (System
// Settings > Battery, the key CHLS of Opd2515SmcProto.h). Each is kept by itself, in percent, 0 or 100 = none, and the lower one is in force.
// So neither can undo the other: whoever takes his limit away, or sends it again after a restart, leaves the other one's standing.
struct ChargeLimitWishes { uint8_t own, macos; };

static inline void chargeLimitApply(ChargeLimitState &st, const ChargeLimitWishes &w) {
    const uint8_t own = w.own == 0u ? 100u : w.own, macos = w.macos == 0u ? 100u : w.macos, lower = own < macos ? own : macos;
    st.raised = st.enabled && lower > st.limitPct;
    st.enabled = lower < 100u;
    if (st.enabled) st.limitPct = lower;
}

enum ChargeLimitAction : uint8_t {
    kChgActionNone   = 0,
    kChgActionPause  = 1, // send op=0x300 prop=70 val=0
    kChgActionResume = 2, // send op=0x300 prop=70 val=1
};

static inline void chargeLimitInit(ChargeLimitState &st, bool enabled = false, uint8_t limitPct = 80u) {
    st.enabled = enabled;
    st.limitPct = (limitPct < kChgLimitMinPct) ? kChgLimitMinPct
                : (limitPct > kChgLimitMaxPct) ? kChgLimitMaxPct : limitPct;
    st.paused = false;
    st.pauseCount = 0u;
    st.resumeCount = 0u;
    st.raised = false;
}

static inline ChargeLimitAction chargeLimitEval(ChargeLimitState &st,
                                                bool telemetryValid,
                                                bool usbOnline,
                                                uint32_t socPct,
                                                bool inputSuspActive) {
    // Safety: if disabled, invalid telemetry, unplugged, or input_suspend active -> ensure resumed.
    if (!(st.enabled || st.bypass) || !telemetryValid || !usbOnline || inputSuspActive || (st.limitPct >= 100u && !st.bypass)) {
        if (st.paused) {
            st.paused = false;
            st.resumeCount++;
            return kChgActionResume;
        }
        return kChgActionNone;
    }
    if (socPct < kChgAlwaysBelowPct) {
        if (st.paused) {
            st.paused = false;
            st.resumeCount++;
            return kChgActionResume;
        }
        return kChgActionNone;
    }
    if (st.bypass) {
        if (st.paused || socPct < kChgAlwaysBelowPct + kChgLimitHystPct) return kChgActionNone;
        st.paused = true;
        st.pauseCount++;
        return kChgActionPause;
    }
    const uint32_t gap = st.raised ? 1u : st.gapPct != 0u ? st.gapPct : kChgLimitHystPct;
    st.raised = false;
    const uint32_t resumeFloor = (st.limitPct > gap) ? (st.limitPct - gap) : 50u;
    if (!st.paused && socPct >= st.limitPct) {
        st.paused = true;
        st.pauseCount++;
        return kChgActionPause;
    }
    if (st.paused && socPct <= resumeFloor) {
        st.paused = false;
        st.resumeCount++;
        return kChgActionResume;
    }
    return kChgActionNone;
}

// What macOS is told as the reason: held by the limit, not by bypass and not without a charger.
static inline bool chargeLimitHolds(const ChargeLimitState &st, bool usbOnline) { return usbOnline && st.paused && st.enabled && !st.bypass; }

// ---- A2.3: Under-OLED tcs3720 Auto-Brightness Curve & Smoothing ----
constexpr uint32_t kAlsMinDbv = 175u;  // 5% of 3515
constexpr uint32_t kAlsMaxDbv = 3515u; // BOE XN254 normal SDR max DBV

struct AutoBrightnessState {
    bool     enabled;
    int32_t  lastRawMilliLux;
    int32_t  compMilliLux;
    int32_t  anchorMilliLux; // hysteresis anchor
    uint32_t currentPct;     // 1..100
    uint32_t targetPct;      // 1..100
    uint64_t lastStepMs;
    uint32_t updates;
    uint32_t targetDbv;      // continuous 12-bit target DBV [175..3515]
};

static inline void autoBrightnessInit(AutoBrightnessState &st, uint32_t initialPct = 55u) {
    st.enabled = false;
    st.lastRawMilliLux = 0;
    st.compMilliLux = 0;
    st.anchorMilliLux = -1;
    st.currentPct = (initialPct < 1u) ? 1u : (initialPct > 100u ? 100u : initialPct);
    st.targetPct = st.currentPct;
    st.lastStepMs = 0u;
    st.updates = 0u;
    st.targetDbv = (st.currentPct * kAlsMaxDbv) / 100u;
}

// Under-OLED emission leakage compensation. The brightness percentage is linear in
// DBV and panel light grows with its 2.2 power. 129 lux at 100% fits readings on
// OPD2515 at 20/40/60/80% (5/18/42/79 lux). It varies with what the screen shows.
static inline int32_t oledLeakMilliLux(uint32_t oledPct) {
    static const int32_t kLeak[11] = { 0, 813, 3740, 9120, 17160, 28070, 41930, 58860, 78950, 102300, 129000 };
    if (oledPct >= 100u) return kLeak[10];
    const uint32_t i = oledPct / 10u;
    return kLeak[i] + (kLeak[i + 1u] - kLeak[i]) * static_cast<int32_t>(oledPct % 10u) / 10;
}
static inline int32_t oledLeakMilliLuxDbv(uint32_t dbv) {
    static const int32_t kLeak[11] = { 0, 813, 3740, 9120, 17160, 28070, 41930, 58860, 78950, 102300, 129000 };
    if (dbv >= kAlsMaxDbv) return kLeak[10];
    const uint32_t scaled = (dbv * 1000u) / kAlsMaxDbv; // 0..999 (permille of max DBV)
    const uint32_t i = scaled / 100u;
    const uint32_t rem = scaled % 100u;
    return kLeak[i] + static_cast<int32_t>((static_cast<int64_t>(kLeak[i + 1u] - kLeak[i]) * static_cast<int64_t>(rem)) / 100);
}
static inline int32_t compensateUnderOledLux(int32_t rawMilliLux, uint32_t oledPct) {
    if (rawMilliLux <= 0) return 0;
    const int32_t comp = rawMilliLux - oledLeakMilliLux(oledPct);
    return comp > 0 ? comp : 0;
}
static inline int32_t compensateUnderOledLuxDbv(int32_t rawMilliLux, uint32_t oledDbv) {
    if (rawMilliLux <= 0) return 0;
    const int32_t comp = rawMilliLux - oledLeakMilliLuxDbv(oledDbv);
    return comp > 0 ? comp : 0;
}

// Piece-wise monotonic lux (in milli-lux) -> OLED brightness % [8..100].
static inline uint32_t luxToBrightnessPct(int32_t milliLux) {
    struct Knot { int32_t mlux; uint32_t pct; };
    static const Knot kCurve[] = {
        {       0,   8u },
        {   10000,  18u }, // 10 lux (dim room)
        {   50000,  30u }, // 50 lux (indoor dark)
        {  200000,  46u }, // 200 lux (office)
        {  500000,  62u }, // 500 lux (bright indoor)
        { 1500000,  80u }, // 1500 lux (near window)
        { 5000000, 100u }, // 5000+ lux (outdoor)
    };
    if (milliLux <= kCurve[0].mlux) return kCurve[0].pct;
    constexpr unsigned kN = sizeof(kCurve) / sizeof(kCurve[0]);
    for (unsigned i = 1u; i < kN; ++i) {
        if (milliLux <= kCurve[i].mlux) {
            const int64_t dx = kCurve[i].mlux - kCurve[i - 1].mlux;
            const int64_t dy = static_cast<int64_t>(kCurve[i].pct) - static_cast<int64_t>(kCurve[i - 1].pct);
            const int64_t off = milliLux - kCurve[i - 1].mlux;
            return static_cast<uint32_t>(static_cast<int64_t>(kCurve[i - 1].pct) + (dy * off + dx / 2) / dx);
        }
    }
    return 100u;
}

// Continuous 12-bit DBV mapping [281..3515] matching luxToBrightnessPct knots with 35x finer precision.
static inline uint32_t luxToBrightnessDbv(int32_t milliLux) {
    struct Knot { int32_t mlux; uint32_t dbv; };
    static const Knot kCurve[] = {
        {       0,  281u }, //   8%
        {   10000,  633u }, //  18% (10 lux dim room)
        {   50000, 1055u }, //  30% (50 lux indoor dark)
        {  200000, 1617u }, //  46% (200 lux office)
        {  500000, 2179u }, //  62% (500 lux bright indoor)
        { 1500000, 2812u }, //  80% (1500 lux near window)
        { 5000000, 3515u }, // 100% (5000+ lux outdoor)
    };
    if (milliLux <= kCurve[0].mlux) return kCurve[0].dbv;
    constexpr unsigned kN = sizeof(kCurve) / sizeof(kCurve[0]);
    for (unsigned i = 1u; i < kN; ++i) {
        if (milliLux <= kCurve[i].mlux) {
            const int64_t dx = kCurve[i].mlux - kCurve[i - 1].mlux;
            const int64_t dy = static_cast<int64_t>(kCurve[i].dbv) - static_cast<int64_t>(kCurve[i - 1].dbv);
            const int64_t off = milliLux - kCurve[i - 1].mlux;
            return static_cast<uint32_t>(static_cast<int64_t>(kCurve[i - 1].dbv) + (dy * off + dx / 2) / dx);
        }
    }
    return kAlsMaxDbv;
}

// One 60 Hz (~16 ms) perceptually-uniform Weber-Fechner DBV step toward targetDbv.
// Because OLED luminance grows as ~DBV^2.2 and human brightness perception is logarithmic,
// constant relative DBV stepping with soft ease-out produces step-free transitions across 5%..100%.
static inline uint32_t smoothBacklightStep(uint32_t curDbv, uint32_t targetDbv) {
    if (curDbv == targetDbv) return curDbv;
    const bool up = targetDbv > curDbv;
    const uint32_t dist = up ? (targetDbv - curDbv) : (curDbv - targetDbv);
    // Brighten: ~1.8% DBV per 16ms (~1.5s for 5x jump); Dim: ~1.0% DBV per 16ms (~2.6s for 5x drop)
    uint32_t maxStep = up ? ((curDbv * 18u + 500u) / 1000u)
                          : ((curDbv * 10u + 500u) / 1000u);
    if (maxStep < 1u) maxStep = 1u;
    // Soft ease-out deceleration near targetDbv
    const uint32_t easeStep = up ? (dist / 8u + 1u) : (dist / 12u + 1u);
    uint32_t step = (maxStep < easeStep) ? maxStep : easeStep;
    if (step < 1u) step = 1u;
    if (step > dist) step = dist;
    return up ? (curDbv + step) : (curDbv - step);
}

// Continuous-target ALS controller for 60 Hz hardware DBV ramping.
// Works cleanly with on-change `wise_rgb` sensors: updates targetDbv whenever compensated lux
// exits the hysteresis deadband and lets the 60 Hz perceptual ramp perform silky transitions.
static inline bool autoBrightnessSmoothTarget(AutoBrightnessState &st, int32_t rawMilliLux,
                                              uint32_t liveDbv, uint64_t nowMs, uint32_t *outTargetDbv) {
    st.lastRawMilliLux = rawMilliLux;
    if (liveDbv < kAlsMinDbv) liveDbv = kAlsMinDbv;
    if (liveDbv > kAlsMaxDbv) liveDbv = kAlsMaxDbv;
    uint32_t livePct = (liveDbv * 100u + kAlsMaxDbv / 2u) / kAlsMaxDbv;
    if (livePct < 5u) livePct = 5u;
    if (livePct > 100u) livePct = 100u;
    st.currentPct = livePct;

    const int32_t comp = compensateUnderOledLuxDbv(rawMilliLux, liveDbv);
    st.compMilliLux = comp;
    if (!st.enabled) return false;

    const bool first = (st.anchorMilliLux < 0);
    if (!first) {
        const int32_t diff = (comp >= st.anchorMilliLux) ? (comp - st.anchorMilliLux) : (st.anchorMilliLux - comp);
        const int32_t relThresh = st.anchorMilliLux / 8; // 12.5% relative deadband
        const int32_t thresh = (relThresh > 12000) ? relThresh : 12000;
        if (diff < thresh) return false;
    }

    const uint32_t desiredDbv = luxToBrightnessDbv(comp);
    if (!first) {
        const uint32_t dbvDiff = (desiredDbv >= st.targetDbv) ? (desiredDbv - st.targetDbv) : (st.targetDbv - desiredDbv);
        if (dbvDiff < 12u) return false; // ignore sub-0.35% target micro-chatter
    }

    st.anchorMilliLux = comp;
    st.targetDbv = desiredDbv;
    st.targetPct = (desiredDbv * 100u + kAlsMaxDbv / 2u) / kAlsMaxDbv;
    if (st.targetPct < 5u) st.targetPct = 5u;
    if (st.targetPct > 100u) st.targetPct = 100u;
    st.lastStepMs = nowMs;
    st.updates++;
    if (outTargetDbv) *outTargetDbv = desiredDbv;
    return true;
}

// Feed a new raw under-OLED lux reading. Returns true if brightness should step to *outPct.
static inline bool autoBrightnessUpdate(AutoBrightnessState &st, int32_t rawMilliLux,
                                        uint32_t liveOledPct, uint64_t nowMs, uint32_t *outPct) {
    st.lastRawMilliLux = rawMilliLux;
    st.currentPct = (liveOledPct < 1u) ? 1u : (liveOledPct > 100u ? 100u : liveOledPct);
    const int32_t comp = compensateUnderOledLux(rawMilliLux, st.currentPct);
    st.compMilliLux = comp;
    if (!st.enabled) return false;

    // Hysteresis deadband: ignore <15% relative change AND <15 lux absolute change
    if (st.anchorMilliLux >= 0) {
        const int32_t diff = (comp >= st.anchorMilliLux) ? (comp - st.anchorMilliLux) : (st.anchorMilliLux - comp);
        const int32_t relThresh = st.anchorMilliLux / 7; // ~14.3%
        const int32_t thresh = (relThresh > 15000) ? relThresh : 15000;
        if (diff < thresh && st.targetPct == st.currentPct) {
            return false;
        }
        if (diff >= thresh) {
            st.anchorMilliLux = comp;
            st.targetPct = luxToBrightnessPct(comp);
        }
    } else {
        st.anchorMilliLux = comp;
        st.targetPct = luxToBrightnessPct(comp);
    }

    if (st.targetPct == st.currentPct) return false;
    // Asymmetric rate limit: brighten every >=250ms (+4%), dim every >=500ms (-2%)
    const bool up = st.targetPct > st.currentPct;
    const uint64_t minGap = up ? 250ULL : 500ULL;
    if (st.lastStepMs != 0u && nowMs - st.lastStepMs < minGap) return false;

    uint32_t next = st.currentPct;
    if (up) {
        const uint32_t step = (st.targetPct - st.currentPct > 4u) ? 4u : (st.targetPct - st.currentPct);
        next = st.currentPct + step;
    } else {
        const uint32_t step = (st.currentPct - st.targetPct > 2u) ? 2u : (st.currentPct - st.targetPct);
        next = st.currentPct - step;
    }
    st.currentPct = next;
    st.lastStepMs = nowMs;
    st.updates++;
    if (outPct) *outPct = next;
    return true;
}

// ---- A2.4: bu52053nvx Hall Magnetic Cover State Machine ----
// Verified polarity on OPD2515: data[0] >= 500 milli => FAR/OPEN, < 500 milli => NEAR/CLOSED.
enum HallAction : uint8_t {
    kHallActionNone       = 0,
    kHallActionCloseSleep = 1,
    kHallActionOpenWake   = 2,
};

struct HallCoverState {
    bool     enabled;
    bool     initialized;
    bool     closed;       // debounced cover state
    uint64_t lastEdgeMs;
    uint32_t closeCount;
    uint32_t openCount;
};

static inline void hallCoverInit(HallCoverState &st, bool enabled = true) {
    st.enabled = enabled;
    st.initialized = false;
    st.closed = false;
    st.lastEdgeMs = 0u;
    st.closeCount = 0u;
    st.openCount = 0u;
}

static inline HallAction hallCoverUpdate(HallCoverState &st, int32_t rawMilli, uint64_t nowMs) {
    const bool isClosed = (rawMilli < 500);
    if (!st.initialized) {
        st.initialized = true;
        st.closed = isClosed;
        st.lastEdgeMs = nowMs;
        return kHallActionNone; // Never trigger sleep/wake on initial state report
    }
    if (isClosed == st.closed) return kHallActionNone;
    // 150 ms edge debounce
    if (nowMs >= st.lastEdgeMs && (nowMs - st.lastEdgeMs) < 150ULL) {
        return kHallActionNone;
    }
    st.closed = isClosed;
    st.lastEdgeMs = nowMs;
    if (!st.enabled) return kHallActionNone;
    if (isClosed) {
        st.closeCount++;
        return kHallActionCloseSleep;
    }
    st.openCount++;
    return kHallActionOpenWake;
}

} // namespace opd2515_aux

#endif // OPD2515_AUX_PROTO_H
