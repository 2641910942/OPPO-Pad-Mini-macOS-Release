// SPDX-License-Identifier: BSD-2-Clause-Patent
// Idle display policy and the fixed-width, one-way root request ABI.
#pragma once

#include <stdint.h>
#include <string.h>

namespace opd_idle {

constexpr uint32_t kDefaultMode = 0; // opt in via btn idle, sysctl or OPDTouchControl
inline uint64_t nextModeToken(uint64_t previous, uint32_t mode) {
    if (mode > 2 || (previous & 3u) == mode) return previous;
    return ((previous + 4ull) & ~3ull) | mode;
}

struct DisplayPort {
    uint32_t orient, pin;
    bool hpd, link, s2, dpu, audio, training;
};
inline bool activeDisplay(DisplayPort dp) {
    // A USB dock can advertise orientation and pin assignment indefinitely.
    return dp.hpd || dp.link || dp.s2 || dp.dpu ||
           dp.audio || dp.training;
}
// The camera frame poll returns -2 only for an inactive stream. A frame,
// timeout before the first frame, interruption or missing device all veto.
inline bool cameraBusy(int frameResult) { return frameResult != -2; }
// Opaque equality token. Keep the raw timestamp for age calculations.
// The debounced cover bit invalidates in-flight work before the Hall worker runs.
inline uint64_t activityToken(uint64_t input, bool hallEnabled, bool closed) {
    return (input << 1) | static_cast<uint64_t>(hallEnabled && closed);
}

inline bool fiveLanes(uint32_t mask) { return mask == 0x1fu; }
inline bool panelSleepComplete(uint32_t dcsMask, uint32_t enterMask, uint32_t activeMask) {
    return dcsMask == 7u && fiveLanes(enterMask) && fiveLanes(activeMask);
}

struct Identity {
    int pid;
    uint64_t birth;
};
inline bool sameJob(Identity a, Identity b) {
    return a.pid > 0 && a.birth && a.pid == b.pid && a.birth == b.birth;
}

inline bool displayType(const char *type) {
    return type && (!strcmp(type, "PreventUserIdleDisplaySleep") ||
                    !strcmp(type, "NoDisplaySleepAssertion") ||
                    !strcmp(type, "InternalPreventDisplaySleep"));
}

inline bool assertionBlocks(Identity job, int pid, int level,
                            const char *type, const char *trueType = nullptr) {
    if (pid <= 0 || (level != 0 && level != 255) || (!type && !trueType)) return true;
    if (!level) return false;
    if (!displayType(type) && !displayType(trueType)) return false;
    if (type && trueType && strcmp(type, trueType)) return true;
    return !job.birth || job.pid != pid;
}

// Unknown includes a loaded job whose metadata or process cannot be verified.
// Only an absent job may proceed without finding its own display assertion.
enum class JobState { Unknown, Absent, Verified };
struct AwakeJob {
    JobState state;
    Identity identity;

    bool matches(AwakeJob other) const {
        return state == other.state && (state == JobState::Absent ||
            (state == JobState::Verified && sameJob(identity, other.identity)));
    }
};
struct DisplayAssertions {
    AwakeJob job;
    bool found = false;
    bool blocked = false;

    void add(int pid, int level, const char *type, const char *trueType = nullptr) {
        const Identity exempt = job.state == JobState::Verified ? job.identity : Identity{};
        if (assertionBlocks(exempt, pid, level, type, trueType)) blocked = true;
        else if (level && pid == exempt.pid && displayType(trueType ? trueType : type)) found = true;
    }

    bool clear() const {
        return !blocked && (job.state == JobState::Absent ||
            (job.state == JobState::Verified && found));
    }
};

enum class Supply { Unknown, Battery, AC };
struct Preference {
    bool integer;
    int64_t minutes;
};
// UINT64_MAX denotes a missing or malformed setting. Zero is a valid "never".
inline uint64_t timeoutSec(Supply supply, Preference battery, Preference ac) {
    const Preference p = supply == Supply::Battery ? battery : ac;
    if (supply == Supply::Unknown || !p.integer || p.minutes < 0 ||
        static_cast<uint64_t>(p.minutes) > UINT64_MAX / 60) return UINT64_MAX;
    return static_cast<uint64_t>(p.minutes) * 60;
}

struct Hardware {
    uint64_t epoch, activity, modeToken, wakeAge;
    bool screenOff, dp, camera, lpm, inputBusy;
    uint64_t inputAge = UINT64_MAX;
    uint32_t mode() const { return modeToken & 3u; }
};
struct Request {
    uint64_t epoch, activity, modeToken, seq, issuedMs;
    uint32_t ttlMs, version;
};
static_assert(sizeof(Request) == 48, "idle_display_request v1");
enum class Reject { None, Invalid, Disabled, Off, Epoch, Expired, Input, DP, Camera, LPM, Replay, Busy, Worker };
inline Reject guardHardware(const Hardware &h) {
    if (h.screenOff) return Reject::Off;
    if (h.dp) return Reject::DP;
    if (h.camera) return Reject::Camera;
    if (h.lpm) return Reject::LPM;
    if (h.inputBusy) return Reject::Input;
    return Reject::None;
}

inline Reject validate(const Hardware &h, const Request &r, uint64_t nowMs) {
    if (r.version != 1 || !r.seq || !r.ttlMs || r.ttlMs > 1000) return Reject::Invalid;
    if (h.mode() != 2 || h.modeToken != r.modeToken) return Reject::Disabled;
    if (h.screenOff) return Reject::Off;
    if (h.epoch != r.epoch) return Reject::Epoch;
    if (nowMs < r.issuedMs || nowMs - r.issuedMs >= r.ttlMs) return Reject::Expired;
    if (h.activity != r.activity) return Reject::Input;
    return guardHardware(h);
}

enum class Session { Unknown, Desktop, Transition, Locked, Other };
struct Console {
    uint32_t uid, audit;
    bool loggedIn, onConsole, cgLocked, ioLocked, loginWindow, otherUser;
};
inline Session classify(const Console &c, uint32_t originalUid, uint32_t originalAudit) {
    if (c.otherUser) return Session::Other;
    if (!c.loggedIn || !c.uid || !c.audit) return Session::Unknown;
    if (originalUid && (c.uid != originalUid || c.audit != originalAudit)) return Session::Other;
    if (c.onConsole && !c.loginWindow && !c.cgLocked && !c.ioLocked) return Session::Desktop;
    // Native shield vs Path 2B fast user switching. IOConsoleLocked alone
    // can also describe startup or an incomplete console handoff.
    if (c.ioLocked && ((c.onConsole && !c.loginWindow && c.cgLocked) || (!c.onConsole && c.loginWindow)))
        return Session::Locked;
    return Session::Transition;
}

enum class State { DISABLED, MONITORING, LOCK_PENDING, OFF_PENDING, SCREEN_OFF, WAKING, BLOCKED, GRACE_LOCK_PENDING };
enum class Action { None, WouldOff, Lock, Submit };
enum class LockReason { None, PreOff, GraceExpired };

constexpr uint64_t kGraceImmediate = 0;
constexpr uint64_t kGraceNever = 0x7fffffffULL; // INT32_MAX ("Never" / screenLock off)
constexpr uint64_t kGraceUnknown = UINT64_MAX;  // fail-closed -> immediate lock

inline uint64_t effectiveGraceSec(uint64_t raw, uint64_t continuousMs) {
    if (raw == kGraceUnknown || raw > kGraceNever) return kGraceImmediate;
    if (raw == kGraceNever) return kGraceNever;
    if (raw > 0 && !continuousMs) return kGraceImmediate; // broken clock fails closed
    return raw;
}

struct Sample {
    Hardware hw;
    Supply supply;
    uint64_t timeout, hidIdle, nowMs;
    Session session;
    bool clear, uiClaimed;
    uint64_t graceSec = kGraceImmediate;
    uint64_t continuousMs = 0;

    uint64_t idleSeconds() const {
        const uint64_t idle = hidIdle < hw.wakeAge ? hidIdle : hw.wakeAge;
        return hw.inputAge < idle ? hw.inputAge : idle;
    }
};

struct PollInterval {
    uint32_t delayMs, leewayMs;
};
inline PollInterval nextPoll(bool confirming, const Sample &s) {
    if (confirming) return {200, 10};
    if (s.hw.screenOff) return {30000, 2000};
    if (!s.hw.mode() || !s.timeout) return {60000, 5000};
    const uint64_t idle = s.idleSeconds();
    if (idle >= s.timeout) return {2000, 200}; // retry a blocked or rejected request
    const uint64_t left = s.timeout - idle;
    // Clamp in seconds before converting, including the unavailable timeout sentinel.
    const uint32_t ms = left >= 30 ? 15000 : left <= 2 ? 1000 : static_cast<uint32_t>(left * 500);
    return {ms, ms / 10};
}

inline PollInterval clampPollForGrace(PollInterval base, uint64_t remainingMs, bool sessionResolved = true) {
    if (remainingMs == UINT64_MAX || base.delayMs <= 200u) return base;
    if (remainingMs == 0 && !sessionResolved) {
        // Avoid spinning at 200 ms if session classification is transiently unavailable while dark.
        const uint32_t backoff = 2000u;
        return base.delayMs <= backoff ? base : PollInterval{backoff, 200u};
    }
    if (remainingMs >= base.delayMs) return base;
    const uint32_t ms = remainingMs < 200 ? 200u : static_cast<uint32_t>(remainingMs);
    const uint32_t leeway = ms / 10u < 10u ? 10u : ms / 10u;
    return {ms, leeway};
}

constexpr uint64_t kIntentMs = 2000;
constexpr uint64_t kLockMs = 8000;
constexpr uint64_t kGraceSettleMs = 2000; // exceeds 500 ms kernel TTL + 500 ms sample staleness

struct LockIntentValidation {
    Hardware hw;
    uint64_t intentSeq, intentModeToken, intentEpoch, intentActivity;
    uint64_t nowMs, hidIdleSec;
    bool graceExpired, hidIdleValid, sessionReady;
};

// Pure single-source validation shared by OPDTouchControl (OPDIdleLockIsCurrent) and Gate C.
inline bool validateIdleLockIntent(const LockIntentValidation &v) {
    if (!v.intentSeq || v.nowMs < v.intentSeq || v.nowMs - v.intentSeq >= kIntentMs) return false;
    if (!v.sessionReady) return false;
    if (v.hw.mode() != 2 || v.hw.modeToken != v.intentModeToken) return false;
    if (v.graceExpired) {
        // Grace-period expiry can fire while the panel is still dark or on the immediate
        // wake edge (where wake input resets HID idle and advances epoch by 1).
        const bool nextEpoch = (v.intentEpoch < UINT64_MAX) && (v.hw.epoch == v.intentEpoch + 1);
        return v.hw.epoch == v.intentEpoch || nextEpoch;
    }
    return guardHardware(v.hw) == Reject::None &&
           v.hw.epoch == v.intentEpoch &&
           v.hw.activity == v.intentActivity &&
           v.hidIdleValid && v.hidIdleSec >= kIntentMs / 1000;
}

struct Policy {
    State state = State::DISABLED;
    Request pending{};
    Supply supply = Supply::Unknown;
    uint64_t timeout = UINT64_MAX;
    uint64_t changedMs = 0;
    uint64_t attemptedMs = 0;
    uint64_t observedToken = 0;

    // Grace-period state for unlocked idle screen-off (0 < graceSec < kGraceNever).
    bool graceArmed = false;
    uint64_t graceOffMs = 0;        // continuousMs when unlocked idle Submit was issued
    uint64_t graceSubmitMs = 0;     // nowMs when unlocked idle Submit was issued (survives stop())
    uint64_t graceSubmitEpoch = 0;  // hw.epoch at Submit; panel-off = +1, wake = +2
    uint64_t graceModeToken = 0;    // hw.modeToken at Submit
    uint64_t graceLockMs = 0;       // nowMs when GraceExpired Action::Lock was issued
    uint64_t graceWakeWaitMs = 0;   // nowMs when wake observed transient Unknown/Transition session
    bool graceDarkLockAttempted = false; // dark-screen expiry timed out; suppress dark storm, keep wake lock
    bool graceLockWasDark = false;       // active GRACE_LOCK_PENDING started while screenOff
    LockReason lockReason = LockReason::None;
    bool lastGraceLockSucceeded = false;

    void clearGrace() {
        graceArmed = false;
        graceOffMs = 0;
        graceSubmitMs = 0;
        graceSubmitEpoch = 0;
        graceModeToken = 0;
        graceLockMs = 0;
        graceWakeWaitMs = 0;
        graceDarkLockAttempted = false;
        graceLockWasDark = false;
    }

    bool confirming() const {
        return state == State::LOCK_PENDING || state == State::OFF_PENDING ||
               state == State::GRACE_LOCK_PENDING;
    }

    bool graceExpired(const Sample &s) const {
        const uint64_t eff = effectiveGraceSec(s.graceSec, s.continuousMs);
        if (eff == kGraceNever) return false;
        if (eff == kGraceImmediate) return true;
        if (!s.continuousMs || s.continuousMs < graceOffMs) return true; // fail-closed on clock anomaly
        return (s.continuousMs - graceOffMs) >= eff * 1000ULL;
    }

    uint64_t graceRemainingMs(const Sample &s) const {
        if (!graceArmed) return UINT64_MAX;
        const uint64_t eff = effectiveGraceSec(s.graceSec, s.continuousMs);
        if (eff == kGraceNever) return UINT64_MAX;
        if (eff == kGraceImmediate || !s.continuousMs || s.continuousMs < graceOffMs) return 0;
        const uint64_t elapsed = s.continuousMs - graceOffMs;
        const uint64_t limit = eff * 1000ULL;
        return elapsed >= limit ? 0 : limit - elapsed;
    }

    Action stop(State next) {
        state = next;
        pending = {};
        graceLockWasDark = false;
        return Action::None;
    }

    Action resetAll(State next) {
        clearGrace();
        lockReason = LockReason::None;
        lastGraceLockSucceeded = false;
        return stop(next);
    }

    // Roll back an unlocked idle Submit that the kernel rejected synchronously.
    void cancelSubmit() {
        clearGrace();
        lockReason = LockReason::None;
        pending = {};
    }

    Action step(const Sample &s) {
        const Hardware &h = s.hw;
        lastGraceLockSucceeded = false;
        if (!h.mode()) return resetAll(State::DISABLED);

        // Wait for an expired-grace lock to complete (at most one lock per off-cycle).
        // Only Session::Locked is positive lock evidence; Session::Transition / Unknown must
        // keep waiting so gIntent is not cancelled before OPDTouchControl claims it.
        if (state == State::GRACE_LOCK_PENDING) {
            if (h.mode() != 2 || h.modeToken != graceModeToken) return resetAll(State::BLOCKED);
            if (s.session == Session::Locked) {
                clearGrace();
                lockReason = LockReason::None;
                lastGraceLockSucceeded = true;
                return stop(h.screenOff ? State::SCREEN_OFF : State::WAKING);
            }
            if (s.session == Session::Other) {
                return resetAll(h.screenOff ? State::SCREEN_OFF : State::BLOCKED);
            }
            const uint64_t elapsed = s.nowMs >= graceLockMs ? s.nowMs - graceLockMs : kLockMs;
            if (elapsed >= kLockMs || (!s.uiClaimed && elapsed >= kIntentMs)) {
                if (graceLockWasDark) {
                    // Suppress further dark-screen retries (zero dark storm / spin), but preserve
                    // graceArmed so waking the panel still gets one wake-time lock (never fail open).
                    graceDarkLockAttempted = true;
                    lockReason = LockReason::None;
                    return stop(h.screenOff ? State::SCREEN_OFF : State::WAKING);
                }
                return resetAll(h.screenOff ? State::SCREEN_OFF : State::BLOCKED);
            }
            return Action::None;
        }

        // Monitor an active unlocked idle screen-off grace window across awake and deep sleep.
        if (graceArmed) {
            if (h.mode() != 2 || h.modeToken != graceModeToken) {
                clearGrace();
                lockReason = LockReason::None;
            } else if (h.screenOff) {
                graceWakeWaitMs = 0;
                if (s.session == Session::Locked || s.session == Session::Other) {
                    clearGrace();
                    lockReason = LockReason::None;
                    observedToken = 0;
                    return stop(State::SCREEN_OFF);
                }
                if (!graceDarkLockAttempted && s.session == Session::Desktop && graceExpired(s)) {
                    graceLockMs = s.nowMs;
                    pending = {h.epoch, h.activity, h.modeToken, s.nowMs, 0, 0, 1};
                    lockReason = LockReason::GraceExpired;
                    graceLockWasDark = true;
                    state = State::GRACE_LOCK_PENDING;
                    return Action::Lock;
                }
                observedToken = 0;
                return stop(State::SCREEN_OFF);
            } else if (graceSubmitEpoch <= UINT64_MAX - 2 && h.epoch >= graceSubmitEpoch + 2) {
                // Completed off->on cycle (+1 panel off, +2 panel on), including after deep sleep.
                if (s.session == Session::Locked || s.session == Session::Other) {
                    clearGrace();
                    lockReason = LockReason::None;
                    return stop(State::WAKING);
                }
                if (s.session == Session::Unknown || s.session == Session::Transition) {
                    // Fail closed on transient wake handoff: wait for console session to settle.
                    if (!graceWakeWaitMs) graceWakeWaitMs = s.nowMs;
                    const uint64_t waited = s.nowMs >= graceWakeWaitMs ? s.nowMs - graceWakeWaitMs : kLockMs;
                    if (waited < kLockMs) {
                        state = State::WAKING;
                        pending = {};
                        return Action::None;
                    }
                    return resetAll(State::BLOCKED);
                }
                graceWakeWaitMs = 0;
                if (s.session == Session::Desktop && graceExpired(s)) {
                    graceLockMs = s.nowMs;
                    pending = {h.epoch, h.activity, h.modeToken, s.nowMs, 0, 0, 1};
                    lockReason = LockReason::GraceExpired;
                    graceLockWasDark = false;
                    state = State::GRACE_LOCK_PENDING;
                    return Action::Lock;
                }
                clearGrace();
                lockReason = LockReason::None;
                return stop(State::WAKING);
            } else {
                // Either panel has not started turning off (epoch == submitEpoch) or we observed
                // a lockless torn read during panel sleep-in (epoch == submitEpoch + 1, !screenOff).
                // Keep graceArmed across the full settle window (independent of pending.ttlMs / stop()).
                if (graceSubmitMs && s.nowMs >= graceSubmitMs &&
                    s.nowMs - graceSubmitMs < kGraceSettleMs) {
                    return Action::None;
                }
                clearGrace();
                lockReason = LockReason::None;
            }
        }

        if (h.screenOff) {
            observedToken = 0;
            return stop(State::SCREEN_OFF);
        }
        if (state == State::SCREEN_OFF) return stop(State::WAKING);

        if (s.supply != supply || s.timeout != timeout) {
            if (supply != Supply::Unknown || confirming()) changedMs = s.nowMs;
            supply = s.supply;
            timeout = s.timeout;
            observedToken = 0;
        }
        const uint64_t idle = s.idleSeconds();
        if (s.clear && idle < timeout) observedToken = 0;
        if (supply == Supply::Unknown || timeout == UINT64_MAX || !s.clear ||
            guardHardware(h) != Reject::None || s.session == Session::Other ||
            s.session == Session::Unknown) return stop(State::BLOCKED);

        if (!timeout || idle < timeout || (changedMs && s.nowMs - changedMs < 10000)) {
            if (idle < timeout) attemptedMs = 0;
            return stop(State::MONITORING);
        }
        if (confirming()) {
            const uint64_t elapsed = s.nowMs - attemptedMs;
            if (h.mode() != 2 || h.modeToken != pending.modeToken ||
                h.epoch != pending.epoch || h.activity != pending.activity ||
                elapsed >= kLockMs || (!s.uiClaimed && elapsed >= kIntentMs))
                return stop(State::BLOCKED);
            if (s.session != Session::Locked) {
                if (state == State::OFF_PENDING) return stop(State::BLOCKED);
                return Action::None;
            }
            if (!s.uiClaimed) return stop(State::BLOCKED);
            if (state == State::LOCK_PENDING) {
                state = State::OFF_PENDING;
                return Action::None; // require a fresh, independent final snapshot
            }
            pending.issuedMs = s.nowMs;
            const uint64_t left = kLockMs - elapsed;
            pending.ttlMs = static_cast<uint32_t>(left < 500 ? left : 500);
            state = State::BLOCKED; // one submission, wait for kernel status
            return Action::Submit;
        }
        if (s.session != Session::Desktop && s.session != Session::Locked)
            return stop(State::BLOCKED);
        if (h.mode() == 1) {
            state = State::MONITORING;
            if (observedToken == h.modeToken) return Action::None;
            observedToken = h.modeToken;
            return Action::WouldOff;
        }
        if (h.mode() != 2) return stop(State::BLOCKED);
        if (s.session == Session::Locked) {
            // A screen saver or a previous lock may already have secured this
            // session. Never repeat a live request or reuse an expired sequence.
            if (pending.issuedMs && s.nowMs - pending.issuedMs < pending.ttlMs)
                return Action::None;
            pending = {h.epoch, h.activity, h.modeToken, s.nowMs, s.nowMs, 500, 1};
            lockReason = LockReason::None;
            state = State::BLOCKED;
            return Action::Submit;
        }
        const uint64_t effGrace = effectiveGraceSec(s.graceSec, s.continuousMs);
        if (effGrace > kGraceImmediate) {
            if (pending.issuedMs && s.nowMs >= pending.issuedMs &&
                s.nowMs - pending.issuedMs < pending.ttlMs) {
                return Action::None;
            }
            pending = {h.epoch, h.activity, h.modeToken, s.nowMs, s.nowMs, 500, 1};
            clearGrace();
            if (effGrace < kGraceNever) {
                graceArmed = true;
                graceOffMs = s.continuousMs;
                graceSubmitMs = s.nowMs;
                graceSubmitEpoch = h.epoch;
                graceModeToken = h.modeToken;
            }
            lockReason = LockReason::None;
            state = State::BLOCKED;
            return Action::Submit;
        }
        if (attemptedMs && s.nowMs - attemptedMs < 60000) return stop(State::BLOCKED);
        attemptedMs = s.nowMs;
        pending = {h.epoch, h.activity, h.modeToken, s.nowMs, 0, 0, 1};
        lockReason = LockReason::PreOff;
        state = State::LOCK_PENDING;
        return Action::Lock;
    }
};

// Pure single-source poll interval selector covering confirming, dark grace deadline,
// dark unresolved-session backoff, wake-handoff wait, and unlocked Submit settle window.
inline PollInterval nextPollForPolicy(const Policy &p, const Sample &s) {
    const PollInterval base = nextPoll(p.confirming(), s);
    if (p.confirming() || !p.graceArmed) return base;
    if (s.hw.screenOff) {
        if (p.graceDarkLockAttempted) return base; // dark retry suppressed; keep 30 s dark poll
        return clampPollForGrace(base, p.graceRemainingMs(s), s.session == Session::Desktop);
    }
    if (p.graceWakeWaitMs != 0 || p.graceDarkLockAttempted) return {200u, 10u};
    // Unlocked Submit settle window (!screenOff): clamp so an interrupted/rejected Submit
    // always disarms promptly at kGraceSettleMs instead of lingering for 15-60 s.
    uint64_t settleRem = 0;
    if (p.graceSubmitMs && s.nowMs >= p.graceSubmitMs &&
        s.nowMs - p.graceSubmitMs < kGraceSettleMs) {
        settleRem = kGraceSettleMs - (s.nowMs - p.graceSubmitMs);
    }
    return clampPollForGrace(base, settleRem, true);
}

} // namespace opd_idle
