// SPDX-License-Identifier: BSD-2-Clause-Patent
// Display idle policy: what to slow down while the picture does not change.
//
// The BOE XN254 is a DSI command-mode panel with its own frame memory, but the DPU runs with
// autorefresh = every TE, so a still picture is fetched from DRAM and sent again with every TE, and
// the panel itself keeps scanning at the selected rate. Two independent savings:
//   slow refresh  autorefresh only every Nth TE while nothing is flipped (undone by the next flip)
//   low rate      panel at 60 Hz while there is neither input nor animation, or, unless `films` is 0,
//                 while all that moves is a film of 30 pictures a second
#pragma once
#include <stdint.h>

namespace opd2515_dispidle {

constexpr uint32_t kSlowAfterMs    = 250u;   // no flip and no input for this long -> slow refresh
constexpr uint32_t kLowRateAfterMs = 1500u;  // no input and no animation for this long -> low rate
constexpr uint32_t kInputActiveMs  = 200u;
constexpr uint32_t kWindowMs       = 100u;   // animation = this many flips inside one window
constexpr uint32_t kAnimFlips      = 3u;
// A film of 30 pictures a second comes out even at 60 Hz as well, each picture for two frames of the panel; 24, 25 and 50 do not. One of 60 does,
// but at 60 Hz nobody can see that something beside it wants more, so it is taken only when asked for (kFilms60).
constexpr uint32_t kFilms30        = 1u, kFilms60 = 2u;   // step()'s films; 0 = none
constexpr uint32_t kFilmWindowMs   = 1000u;
constexpr uint32_t kFilmWindows    = 6u;     // so many in a row are a film; twice as many after each film that ended by itself ...
constexpr uint32_t kFilmWindowsMost = 48u;   // ... up to this: pictures that come at nearly the right rate would switch the panel to and fro
constexpr uint32_t kFilmOver       = 10u;    // so many without a picture of the decoder: the next film is a new one, not the same that had to load for a moment
constexpr uint32_t kFilmApart      = 8u;     // so many pictures the decoder and the panel may be apart; one a second (a clock) is forgiven
constexpr uint32_t kFilmApart60    = 12u;    // of a film of 60: the decoder hands its pictures over in batches, 9 apart were seen on the tablet
constexpr uint32_t kFilmOverFlips  = 6u;     // this many flips in kWindowMs are more than a film of 30 ...
constexpr uint32_t kFilmOverWindow = 34u;    // ... and so are this many before a window is over
constexpr uint32_t kFilmLook       = 5u;     // a film of 60: after so many windows a look at the full rate, then after twice as many ...
constexpr uint32_t kFilmLookMost   = 80u;    // ... up to this
constexpr uint32_t kFilmLookFor    = 2u;     // windows
constexpr uint32_t kAutorefEnable  = 0x80000000u;
constexpr uint32_t kStaleMs        = 100u;   // no step() for this long: the governor's thread has stopped

// tickMs has to be read before the clock, or it can lie in the future.
inline bool stale(uint32_t nowMs, uint32_t tickMs) { return nowMs - tickMs >= kStaleMs; }

// The film that this many flips in ms are the rate of: 30, 60 or 0 = none.
inline uint32_t filmRate(uint32_t flips, uint32_t ms, uint32_t films) {
    const uint32_t perS = ms != 0u ? (flips * 1000u + ms / 2u) / ms : 0u;
    return perS >= 29u && perS <= 32u ? 30u : films >= kFilms60 && perS >= 57u && perS <= 63u ? 60u : 0u;
}

// INTF_TEAR_AUTOREFRESH_CONFIG: bit 31 enable, bits 15:0 TEs per refresh.
inline uint32_t slowAutoref(uint32_t panelHz, uint32_t refreshHz) {
    if (refreshHz == 0u || panelHz == 0u) return kAutorefEnable | 1u;
    uint32_t n = panelHz / refreshHz;
    if (n < 1u) n = 1u;
    if (n > 0xffffu) n = 0xffffu;
    return kAutorefEnable | n;
}

struct Autoref {
    uint32_t normal; // what the register held before
    uint32_t slow;   // what it holds while slowed down, 0 = not slowed down
};

// Returns what to write into the register, 0 = leave it alone. cur = what it holds, only looked at on the way in.
// N counts TEs, so the value has to follow the panel's rate: the low rate comes later than the slow refresh.
inline uint32_t autorefStep(Autoref &a, bool slow, uint32_t cur, uint32_t panelHz, uint32_t refreshHz) {
    if (!slow) {
        const uint32_t back = a.slow != 0u ? a.normal : 0u;
        a.slow = 0u;
        return back;
    }
    const uint32_t want = slowAutoref(panelHz, refreshHz);
    if (a.slow == 0u) {
        if ((cur & kAutorefEnable) == 0u) return 0u;
        a.normal = cur;
    }
    if (want == (a.slow != 0u ? a.slow : cur)) return 0u;
    a.slow = want;
    return want;
}

struct Film {
    uint32_t startMs, startFlips, startDecoded;   // of the window that runs now
    uint32_t shown, made;  // pictures of the last window: given to the panel, decoded
    uint32_t less, more;   // how far the decoder has fallen behind the panel, and got ahead of it
    uint32_t rate, seen;   // of the last window, 0 = no film, and how many in a row had it
    uint32_t need;         // so many in a row are a film
    uint32_t idle;         // so many in a row had no picture of the decoder
    uint32_t look;         // the next look comes after so many more, 0 = no steady film of 60 yet
    bool     missed;
};

struct State {
    uint32_t winStartMs;
    uint32_t winFlips;
    uint32_t lastFlips;
    uint32_t lastFlipMs;
    uint32_t lastAnimMs;
    bool     init;
    bool     lowRate;
    Film     film;
};

struct Want {
    bool slowRefresh;
    bool lowRate;
};

inline void filmReset(Film &f, uint32_t nowMs, uint32_t flips, uint32_t decoded) {
    f = {};
    f.startMs = nowMs;
    f.startFlips = flips;
    f.startDecoded = decoded;
    f.need = kFilmWindows;
}

inline void filmEnd(Film &f) {
    if (f.seen >= f.need) f.need = f.need * 2u < kFilmWindowsMost ? f.need * 2u : kFilmWindowsMost;
    f.seen = 0u;
}

// How far a is ahead of b by now. One picture a window is forgiven, and nothing is kept beyond what one good window makes up for.
inline uint32_t filmApart(uint32_t before, uint32_t a, uint32_t b) {
    const uint32_t sum = before + a, off = b + 1u;
    return sum <= off ? 0u : sum - off < kFilmApart60 + 1u ? sum - off : kFilmApart60 + 1u;
}

// True: for the last f.need windows a film was all that moved. The panel has to be given what the video decoder makes, not more and not less: 24 pictures
// a second and a small thing that moves beside them are 30 as well, and so is a game or a page while a film is decoded that nobody sees.
// winFlips = flips within kWindowMs.
inline bool filmStep(Film &f, uint32_t nowMs, uint32_t flips, uint32_t decoded, uint32_t winFlips, uint32_t films) {
    const uint32_t ms = nowMs - f.startMs, shown = flips - f.startFlips;
    if (ms >= kFilmWindowMs) {
        f.shown = shown;
        f.made = decoded - f.startDecoded;
        f.less = filmApart(f.less, f.shown, f.made);
        f.more = filmApart(f.more, f.made, f.shown);
        const uint32_t looks = filmRate(shown, ms, films), apart = looks == 60u ? kFilmApart60 : kFilmApart;
        const uint32_t rate = f.less <= apart && f.more <= apart ? looks : 0u;
        if (looks != 60u) {   // nothing is kept beyond what one good window makes up for
            if (f.less > kFilmApart + 1u) f.less = kFilmApart + 1u;
            if (f.more > kFilmApart + 1u) f.more = kFilmApart + 1u;
        }
        if (rate != 0u && rate == f.rate) { ++f.seen; f.missed = false; }
        else if (f.seen >= f.need && !f.missed) f.missed = true;   // one bad window (a late picture) is forgiven
        else { filmEnd(f); f.rate = rate; f.seen = rate != 0u ? 1u : 0u; f.missed = false; }
        f.idle = f.made != 0u ? 0u : f.idle + 1u;
        if (f.idle >= kFilmOver) f.need = kFilmWindows;
        f.startMs = nowMs;
        f.startFlips = flips;
        f.startDecoded = decoded;
    } else if (f.rate == 30u && (winFlips >= kFilmOverFlips || shown >= kFilmOverWindow)) filmEnd(f);   // something else moves as well
    if (f.rate != 60u) f.look = 0u;
    else if (f.look == 0u && f.seen >= f.need) f.look = kFilmLook;
    else if (f.look != 0u && f.seen >= f.need + f.look) {     // does something else want more by now?
        f.seen = f.need - kFilmLookFor;
        f.look = f.look * 2u < kFilmLookMost ? f.look * 2u : kFilmLookMost;
    }
    return f.seen >= f.need;
}

// ProMotion adaptive refresh presets (strictly bounded by user's macOS System Settings refresh rate):
//   0 = Off (fixed System Settings refresh rate, no idle slowdown)
//   1 = Balanced (default opd-dispidle=1: 60 Hz panel when userHz > 60, 10 Hz still GRAM transfer,
//       30 fps hands-off compositor pacing after 3.0 s without input; instant wake on touch/HID, 60 fps media floor)
//   2 = Battery Saver (60 Hz panel, 5 Hz GRAM transfer, 30 fps idle compositor pacing after 800 ms)
//   3 = Reading Ultra Saver (60 Hz panel, 2 Hz GRAM transfer, 24 fps idle compositor pacing after 800 ms)
//   4 = Restore boot default (write-only sentinel used by opd-tuned so `opd-dispidle=0` is never clobbered)
constexpr uint32_t kProMotionOff         = 0u;
constexpr uint32_t kProMotionBalanced    = 1u;
constexpr uint32_t kProMotionSaver       = 2u;
constexpr uint32_t kProMotionReading     = 3u;
constexpr uint32_t kProMotionMaxMode     = kProMotionReading;
constexpr uint32_t kProMotionBootDefault = 4u;
constexpr uint32_t kPaceAfterDefaultMs   = 800u;
constexpr uint32_t kPaceAfterBalancedMs  = 3000u;

struct ProMotionConfig {
    uint32_t idleRateHz;      // target panel Hz when idle (only active when < userHz)
    uint32_t idleRefreshHz;   // DPU->panel GRAM transfer Hz when still (0 = off)
    uint32_t idlePaceFps;     // idle compositor VSync pace fps (0 = off, strictly < userHz)
    uint32_t idlePaceAfterMs; // quiet input ms before idlePaceFps engages (0 = off)
};

inline bool resolveProMotionMode(uint32_t mode, ProMotionConfig *out) {
    if (!out || mode > kProMotionMaxMode) return false;
    switch (mode) {
    case kProMotionOff:
        *out = { 0u, 0u, 0u, 0u };
        return true;
    case kProMotionBalanced:
        *out = { 60u, 10u, 30u, kPaceAfterBalancedMs };
        return true;
    case kProMotionSaver:
        *out = { 60u, 5u, 30u, kPaceAfterDefaultMs };
        return true;
    case kProMotionReading:
        *out = { 60u, 2u, 24u, kPaceAfterDefaultMs };
        return true;
    default:
        return false;
    }
}

// Pack (idlePaceFps, idlePaceAfterMs) into a single atomic uint64_t so lockless readers
// never observe a torn (fps, afterMs) pair across mode transitions.
inline uint64_t packIdlePace(uint32_t fps, uint32_t afterMs) {
    return (static_cast<uint64_t>(afterMs) << 32) | static_cast<uint64_t>(fps);
}
inline uint32_t unpackIdlePaceFps(uint64_t packed) {
    return static_cast<uint32_t>(packed & 0xffffffffULL);
}
inline uint32_t unpackIdlePaceAfterMs(uint64_t packed) {
    return static_cast<uint32_t>(packed >> 32);
}

// Match an arbitrary (rate, refresh, pace) tuple back to a known preset, or kProMotionOff if all 0.
inline uint32_t inferProMotionMode(uint32_t rate, uint32_t refresh, uint32_t pace, uint32_t fallbackMode) {
    for (uint32_t m = kProMotionOff; m <= kProMotionMaxMode; ++m) {
        ProMotionConfig cfg{};
        if (resolveProMotionMode(m, &cfg) &&
            cfg.idleRateHz == rate && cfg.idleRefreshHz == refresh && cfg.idlePaceFps == pace) {
            return m;
        }
    }
    return fallbackMode;
}

// Pure zero-kernel-dependency idle compositor pacing policy:
//   - Returns 0 (native userHz) when powerFree, fps==0, afterMs==0, or within afterMs of touch/HID input.
//   - Non-zero afterMs is bounded to [200, 60000] ms; after quiet window, enforces 60 fps floor during mediaActive.
inline uint32_t idlePaceDelayNs(uint32_t idleFps, uint32_t userHz, uint32_t panelHz, bool videoActive);
inline uint32_t computeIdlePaceNs(uint32_t idleFps, uint32_t afterMs, uint32_t userHz, uint32_t panelHz,
                                  uint64_t nowNs, uint64_t lastTouchNs, uint64_t lastHidNs,
                                  bool mediaActive, bool powerFree) {
    if (powerFree || idleFps < 15u || afterMs == 0u) return 0u;
    const uint32_t effUserHz = userHz ? userHz : 120u;
    if (idleFps >= effUserHz) return 0u;
    uint32_t clampedMs = afterMs;
    if (clampedMs < 200u) clampedMs = 200u;
    else if (clampedMs > 60000u) clampedMs = 60000u;
    const uint64_t windowNs = static_cast<uint64_t>(clampedMs) * 1000000ULL;
    auto isRecent = [&](uint64_t tsNs) -> bool {
        if (tsNs == 0ULL) return false;
        if (nowNs <= tsNs) return true; // concurrent input right after nowNs is recent
        return (nowNs - tsNs) < windowNs;
    };
    if (isRecent(lastTouchNs) || isRecent(lastHidNs)) return 0u;
    return idlePaceDelayNs(idleFps, effUserHz, panelHz, mediaActive);
}

// Stateful ProMotion controller (caller serializes access with a lock).
// Keeps preset config, idle state machine, and low-rate gate atomic and free of disable TOCTOU races.
struct Controller {
    uint32_t bootDefaultMode; // 0 if opd-dispidle=0, 1 if opd-dispidle=1
    uint32_t mode;            // 0..3
    uint32_t idleRateHz;
    uint32_t idleRefreshHz;
    uint32_t idlePaceFps;
    uint32_t idlePaceAfterMs;
    uint32_t films = kFilms30;   // a rate of 60 is for films as well: kFilms30 (default), kFilms60; 0 = no. No preset changes it
    uint32_t idleLow;         // 1 when policy wants idleRateHz
    uint32_t lowCnt;
    uint32_t highCnt;
    uint32_t lastTickMs;
    uint32_t lastTryMs;
    State    idleState;
};

struct ApplyResult {
    bool ok;
    bool clearAutoref;
    bool launchFpsWorker;
};

inline void initController(Controller &c, bool bootDispIdle) {
    c = {};
    c.bootDefaultMode = bootDispIdle ? kProMotionBalanced : kProMotionOff;
    ProMotionConfig cfg{};
    (void)resolveProMotionMode(c.bootDefaultMode, &cfg);
    c.mode = c.bootDefaultMode;
    c.idleRateHz = cfg.idleRateHz;
    c.idleRefreshHz = cfg.idleRefreshHz;
    c.idlePaceFps = cfg.idlePaceFps;
    c.idlePaceAfterMs = cfg.idlePaceAfterMs;
}

inline ApplyResult applyPreset(Controller &c, uint32_t requestedMode) {
    const uint32_t effective = (requestedMode == kProMotionBootDefault) ? c.bootDefaultMode : requestedMode;
    ProMotionConfig cfg{};
    if (!resolveProMotionMode(effective, &cfg)) return { false, false, false };
    const bool wasOff = (c.idleRateHz == 0u && c.idleRefreshHz == 0u);
    const bool nowOn  = (cfg.idleRateHz != 0u || cfg.idleRefreshHz != 0u);
    c.mode            = effective;
    c.idleRateHz      = cfg.idleRateHz;
    c.idleRefreshHz   = cfg.idleRefreshHz;
    c.idlePaceFps     = cfg.idlePaceFps;
    c.idlePaceAfterMs = cfg.idlePaceAfterMs;
    // Reset idle state machine on off->on or off transitions so stale timestamps never fire on tick 1.
    if (!nowOn || wasOff) c.idleState = {};
    const bool clearAutoref = (cfg.idleRefreshHz == 0u);
    bool launchWorker = false;
    if (cfg.idleRateHz == 0u && c.idleLow != 0u) {
        c.idleLow = 0u;
        c.highCnt++;
        launchWorker = true;
    }
    return { true, clearAutoref, launchWorker };
}

// Synchronize an explicit `fb idle_fps <fps>` override into Controller without clobbering
// Balanced mode's 3000 ms quiet window when re-applying 30 fps.
inline void syncIdlePace(Controller &c, uint32_t fps) {
    c.idlePaceFps = fps;
    c.mode = inferProMotionMode(c.idleRateHz, c.idleRefreshHz, c.idlePaceFps, c.mode);
    if (fps == 0u) {
        c.idlePaceAfterMs = 0u;
    } else if (c.mode == kProMotionBalanced) {
        c.idlePaceAfterMs = kPaceAfterBalancedMs;
    } else {
        c.idlePaceAfterMs = kPaceAfterDefaultMs;
    }
}

// Re-sync idlePaceAfterMs whenever manual `dpu idle rate`/`refresh` shifts the inferred preset
// (e.g., Balanced refresh=10 <-> Saver refresh=5 both share rate=60, pace=30).
inline void resyncIdlePaceAfterMs(Controller &c) {
    if (c.idlePaceFps == 0u) {
        c.idlePaceAfterMs = 0u;
    } else if (c.mode == kProMotionBalanced) {
        c.idlePaceAfterMs = kPaceAfterBalancedMs;
    } else {
        c.idlePaceAfterMs = kPaceAfterDefaultMs;
    }
}

inline bool setIdleRate(Controller &c, uint32_t rateHz) {
    const bool wasOff = (c.idleRateHz == 0u && c.idleRefreshHz == 0u);
    bool launchWorker = false;
    c.idleRateHz = rateHz;
    if (rateHz == 0u && c.idleLow != 0u) {
        c.idleLow = 0u;
        c.highCnt++;
        launchWorker = true;
    }
    if (wasOff && rateHz != 0u) c.idleState = {};
    c.mode = inferProMotionMode(c.idleRateHz, c.idleRefreshHz, c.idlePaceFps, c.mode);
    resyncIdlePaceAfterMs(c);
    return launchWorker;
}

inline void setIdleRefresh(Controller &c, uint32_t refreshHz) {
    const bool wasOff = (c.idleRateHz == 0u && c.idleRefreshHz == 0u);
    c.idleRefreshHz = refreshHz;
    if (wasOff && refreshHz != 0u) c.idleState = {};
    c.mode = inferProMotionMode(c.idleRateHz, c.idleRefreshHz, c.idlePaceFps, c.mode);
    resyncIdlePaceAfterMs(c);
}

// What the driver takes for the panel's rate after a switch. The rate is in the first of the commands: when a later one fails the panel may have it
// already. After a switch of ours that means 0, not known, so the way back is sent too. What the user selects keeps the old value, as before.
inline uint32_t panelHzAfterSwitch(uint32_t before, uint32_t hz, bool ok, bool policy) {
    return ok ? hz : policy ? 0u : before;
}

// Compute the panel Hz that the kMaskFpsIdle worker should switch to (never returns 0).
inline uint32_t workerTargetHz(const Controller &c, uint32_t userHz) {
    const uint32_t ceiling = userHz ? userHz : 120u;
    if (c.idleLow != 0u && c.idleRateHz != 0u && c.idleRateHz < ceiling) {
        return c.idleRateHz;
    }
    return ceiling;
}

struct TickAction {
    bool active;
    bool wantSlowAutoref;
    bool launchFpsWorker;
};

inline Want step(State &s, uint32_t nowMs, uint32_t flips, uint32_t inputAgoMs, bool off, uint32_t films = 0u, uint32_t decoded = 0u);

inline TickAction tickController(Controller &c, uint32_t nowMs, uint32_t flips, uint32_t inputAgoMs,
                                 bool offOrNotLive, uint32_t userHz, uint32_t curHz, bool hwVblankOn, uint32_t decoded = 0u) {
    if (c.idleRateHz == 0u && c.idleRefreshHz == 0u) {
        return { false, false, false };
    }
    c.lastTickMs = nowMs;
    const Want w = step(c.idleState, nowMs, flips, inputAgoMs, offOrNotLive, c.idleRateHz == 60u ? c.films : 0u, decoded);
    const bool wantSlow = (c.idleRefreshHz != 0u && w.slowRefresh);
    if (c.idleRateHz == 0u || offOrNotLive) {
        return { true, wantSlow, false };
    }
    const uint32_t low = (w.lowRate && c.idleRateHz < userHz && !hwVblankOn) ? 1u : 0u;
    const bool turn = (low != c.idleLow);
    c.idleLow = low;
    if (turn) {
        if (low) c.lowCnt++; else c.highCnt++;
    }
    const uint32_t target = workerTargetHz(c, userHz);
    bool launch = false;
    if (turn || (curHz != target && (nowMs - c.lastTryMs) >= 2000u)) {
        c.lastTryMs = nowMs;
        launch = true;
    }
    return { true, wantSlow, launch };
}

// Compute idle frame pacing delay in ns, strictly bounded by userHz (System Settings ceiling).
// panelHz is the panel's live TE rate (e.g. 60 Hz when idle-lowered from 120 Hz) for harmonic TE alignment.
// Returns 0 when pacing is off or idlePaceFps >= userHz.
inline uint32_t idlePaceDelayNs(uint32_t idlePaceFps, uint32_t userHz, uint32_t panelHz, bool videoActive) {
    if (userHz == 0u) userHz = 120u;
    if (panelHz == 0u) panelHz = userHz;
    if (idlePaceFps < 15u || idlePaceFps >= userHz) return 0u;
    if (videoActive && idlePaceFps < 60u) {
        idlePaceFps = 60u;
        if (idlePaceFps >= userHz) return 0u;
    }
    const uint32_t periodNs = 1000000000u / idlePaceFps;
    const uint32_t halfTeNs = 500000000u / panelHz;
    return (periodNs > halfTeNs + 1000000u) ? (periodNs - halfTeNs) : 0u;
}

// Called every governor tick. inputAgoMs = time since the last touch/HID event (UINT32_MAX = never).
// films = the low rate for a film too (kFilms30, kFilms60); decoded = pictures the video decoder has made so far.
inline Want step(State &s, uint32_t nowMs, uint32_t flips, uint32_t inputAgoMs, bool off, uint32_t films, uint32_t decoded) {
    if (!s.init) {
        s = {};
        s.init = true;
        s.winStartMs = s.lastFlipMs = s.lastAnimMs = nowMs;
        s.lastFlips = flips;
        filmReset(s.film, nowMs, flips, decoded);
    }
    const uint32_t df = flips - s.lastFlips;
    s.lastFlips = flips;
    if (nowMs - s.winStartMs >= kWindowMs) {
        s.winStartMs = nowMs;
        s.winFlips = 0u;
    }
    if (df != 0u) {
        s.winFlips += df;
        s.lastFlipMs = nowMs;
        if (s.winFlips >= kAnimFlips) s.lastAnimMs = nowMs;
    }
    const bool input = inputAgoMs < kInputActiveMs;
    const bool watch = films != 0u && !off && !input;
    const bool film = watch && filmStep(s.film, nowMs, flips, decoded, s.winFlips, films);
    if (!watch) filmReset(s.film, nowMs, flips, decoded);
    if (off) { // the panel sleep path owns the hardware
        s.lastAnimMs = nowMs;
        s.lowRate = false;
        return { false, false };
    }
    if (film) s.lowRate = true;
    else if (input || s.lastAnimMs == nowMs) s.lowRate = false;
    else if (inputAgoMs >= kLowRateAfterMs && nowMs - s.lastAnimMs >= kLowRateAfterMs) s.lowRate = true;
    return { !input && inputAgoMs >= kSlowAfterMs && nowMs - s.lastFlipMs >= kSlowAfterMs, s.lowRate };
}

} // namespace opd2515_dispidle
