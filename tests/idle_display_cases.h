// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Values from the OPD2515 PM / launchd / PAN captures and DSI PHY 0x148.
// These tests drive the same transitions as the daemon and the kernel worker.
#include "Opd2515IdleDisplayProto.h"
#include "Opd2515DisplayProto.h"
#include "OPDIdleDisplayPreferences.h"
#include "OPDIdleDisplayStatus.h"
#include <stdio.h>
#include <initializer_list>
#include <assert.h>

namespace idle_display_tests {
using namespace opd_idle;

inline void testTransitions(Sample v) {
    Policy p;
    v.hw.modeToken = 0;
    assert(p.step(v) == Action::None && p.state == State::DISABLED);
    v.hw.modeToken = 5;
    assert(p.step(v) == Action::WouldOff);
    v.nowMs += 61000;
    assert(p.step(v) == Action::None); // only once per idle interval
    v.hw.modeToken = 10;
    assert(p.step(v) == Action::Lock);
    v.nowMs += 200;
    v.uiClaimed = true;
    v.session = Session::Transition;
    assert(p.step(v) == Action::None && p.state == State::LOCK_PENDING);
    v.nowMs += 4000;
    v.session = Session::Locked;
    assert(p.step(v) == Action::None && p.state == State::OFF_PENDING);

    // A second, independent sample is mandatory after lock confirmation.
    v.nowMs += 200;
    auto veto = [&](Sample updated) {
        Policy copy = p;
        assert(copy.step(updated) == Action::None && !copy.confirming());
    };
    for (auto signal : {&Hardware::dp, &Hardware::camera, &Hardware::inputBusy, &Hardware::lpm}) {
        Sample busy = v;
        busy.hw.*signal = true;
        veto(busy);
    }
    Sample changed = v;
    changed.hw.activity++;
    veto(changed);
    changed = v;
    changed.hw.modeToken += 8; // disabled and re-enabled between polls
    veto(changed);
    changed = v;
    changed.supply = Supply::Battery;
    veto(changed);
    changed = v;
    changed.timeout = 0;
    veto(changed);
    changed = v;
    changed.session = Session::Desktop;
    veto(changed);
    changed = v;
    changed.clear = false;
    veto(changed);
    changed = v;
    changed.hidIdle = 0;
    veto(changed);
    assert(p.step(v) == Action::Submit);
    const Request r = p.pending;
    assert(validate(v.hw, r, v.nowMs) == Reject::None);
    assert(validate(v.hw, r, v.nowMs - 1) == Reject::Expired);
    assert(validate(v.hw, r, v.nowMs + r.ttlMs) == Reject::Expired);
    Hardware hw = v.hw;
    hw.activity++;
    assert(validate(hw, r, v.nowMs) == Reject::Input);
    hw = v.hw;
    hw.lpm = true;
    assert(validate(hw, r, v.nowMs) == Reject::LPM);
    hw.lpm = false;
    hw.dp = true;
    assert(validate(hw, r, v.nowMs) == Reject::DP);
    hw.dp = false;
    hw.camera = true;
    assert(validate(hw, r, v.nowMs) == Reject::Camera);
    assert(p.step(v) == Action::None);
    v.hw.screenOff = true;
    v.hw.epoch++;
    assert(p.step(v) == Action::None && p.state == State::SCREEN_OFF);
    v.hw.screenOff = false;
    v.hw.epoch++;
    v.hw.wakeAge = 0;
    assert(p.step(v) == Action::None && p.state == State::WAKING);
    v.session = Session::Desktop;
    assert(p.step(v) == Action::None && p.state == State::MONITORING);
    v.hw.wakeAge = 900;
    v.timeout = 60;
    assert(p.step(v) == Action::None);
    v.nowMs += 9999;
    assert(p.step(v) == Action::None);
    v.nowMs++;
    assert(p.step(v) == Action::Lock);
    v.nowMs += kIntentMs;
    v.uiClaimed = false;
    assert(p.step(v) == Action::None && p.state == State::BLOCKED);
    assert(p.step(v) == Action::None); // no lock retry storm
}

inline int run() {
    int failures = 0;
    auto check = [&](int n, bool ok, const char *name) {
        if (!ok) {
            printf("T%02d FAIL %s\n", n, name);
            ++failures;
        }
    };
    const Preference battery{true, 5}, ac{true, 10};
    const Hardware hw{7, 123, 6, 900, false, false, false, false, false};
    const Request request{7, 123, 6, 91, 900000, 500, 1};
    auto sample = [&](Supply supply, uint64_t idle) {
        return Sample{hw, supply, timeoutSec(supply, battery, ac), idle, 900000,
                      Session::Desktop, true, false};
    };
    auto due = [&](Supply supply, uint64_t idle) {
        return Policy{}.step(sample(supply, idle)) == Action::Lock;
    };
    check(1, !due(Supply::Battery, 299), "battery before 5 min");
    check(2, due(Supply::Battery, 300), "battery due");
    check(3, !due(Supply::AC, 599), "AC before 10 min");
    check(4, due(Supply::AC, 600), "AC due");
    Sample s = sample(Supply::AC, 86400);
    s.hw.wakeAge = 86400;
    s.timeout = timeoutSec(Supply::AC, battery, {true, 0});
    check(5, s.timeout == 0 && Policy{}.step(s) == Action::None, "never");
    Policy trace;
    int locks = 0;
    // Silent PM activity at 45s intervals leaves HIDIdleTime increasing.
    for (unsigned sec : {488u, 533u, 578u, 599u, 600u, 614u}) {
        s = sample(Supply::AC, sec);
        s.nowMs += (sec - 488) * 1000;
        if (trace.step(s) == Action::Lock) ++locks;
    }
    check(6, locks == 1, "PM refresh must not reset idle or reissue lock");
    constexpr Identity awake{310, 12345};
    constexpr auto display = "PreventUserIdleDisplaySleep";
    const bool own = assertionBlocks(awake, 310, 255, display);
    check(7, !own, "verified desktop-awake");
    check(8, !own && assertionBlocks(awake, 747, 255, display) &&
             assertionBlocks(awake, 747, 255, nullptr, display) &&
             assertionBlocks(awake, 310, 255, "UserIsActive", display), "310 + UU 747");
    check(9, assertionBlocks(awake, 901, 255, display), "manual caffeinate -d");
    check(10, assertionBlocks(awake, 902, 255, display), "other root job same argv");
    check(11, assertionBlocks(awake, 903, 255, "NoDisplaySleepAssertion"), "old alias");
    check(12, !assertionBlocks(awake, 903, 0, display), "level off");
    check(13, !assertionBlocks(awake, 119, 255, "NetworkClientActive") &&
              !assertionBlocks(awake, 119, 255, "PreventUserIdleSystemSleep") &&
              !assertionBlocks(awake, 119, 255, "PreventSystemSleep"), "non-display assertions");
    check(14, !sameJob(awake, {304, 12345}) && !sameJob(awake, {310, 999}) &&
              !sameJob({}, {}) && assertionBlocks({}, 310, 255, display), "job changed or unverified");
    check(15, assertionBlocks(awake, 119, 255, "InternalPreventDisplaySleep"), "powerd delay");
    const DisplayPort dock{2, 4, false, false, false, false, false, false};
    check(16, !activeDisplay(dock), "o=2 pin=4 HPD low without output");
    bool all = true;
    for (auto signal : {&DisplayPort::hpd, &DisplayPort::link, &DisplayPort::s2,
                        &DisplayPort::dpu, &DisplayPort::audio, &DisplayPort::training}) {
        auto dp = dock;
        dp.*signal = true;
        all &= activeDisplay(dp);
    }
    check(17, all, "HPD, link, S2, DPU, audio or training");
    Hardware changed = hw;
    changed.screenOff = true;
    check(18, validate(changed, request, 900001) == Reject::Off, "already off");
    changed.screenOff = false;
    changed.epoch += 2;
    check(19, validate(changed, request, 900001) == Reject::Epoch, "epoch after physical wake");
    s = sample(Supply::Battery, 900);
    s.hw.wakeAge = 1;
    check(20, Policy{}.step(s) == Action::None, "wake age caps stale HID idle");
    auto canceled = [&](bool claimed, bool clear, unsigned elapsed) {
        Policy p;
        Sample v = sample(Supply::Battery, 301);
        if (p.step(v) != Action::Lock) return false;
        v.session = Session::Locked;
        v.uiClaimed = claimed;
        v.clear = clear;
        v.nowMs += elapsed;
        return p.step(v) == Action::None && p.state == State::BLOCKED;
    };
    check(21, canceled(false, true, 100) && canceled(true, true, 9000), "missing UI or expired lock");
    check(22, canceled(true, false, 200), "new assertion during lock");
    changed = hw;
    changed.modeToken = 8;
    check(23, validate(changed, request, 900001) == Reject::Disabled, "hot disable");
    check(24, !fiveLanes(opd2515_disp::dsiPhyLanesInUlps(0x10)) &&
              fiveLanes(opd2515_disp::dsiPhyLanesInUlps(0)) && !fiveLanes(0xff) &&
              !panelSleepComplete(3, 31, 31) && !panelSleepComplete(7, 15, 31) &&
              !panelSleepComplete(7, 31, 15) && panelSleepComplete(7, 31, 31), "0x0f vs 0x1f");
    check(25, timeoutSec(Supply::Battery, {false, 5}, ac) == UINT64_MAX &&
              timeoutSec(Supply::AC, battery, {true, -1}) == UINT64_MAX &&
              timeoutSec(Supply::AC, battery, {true, INT64_MAX}) == UINT64_MAX &&
              timeoutSec(Supply::Unknown, battery, ac) == UINT64_MAX, "bad preference or supply");
    Console cold{0, 0, false, true, false, true, true, false};
    Console takeover{501, 18, true, false, true, true, false, true};
    Console shield{501, 18, true, true, true, true, false, false};
    Console switched{501, 18, true, false, false, true, true, false};
    check(26, classify(cold, 0, 0) != Session::Desktop &&
              classify(shield, 501, 18) == Session::Locked &&
              classify(shield, 0, 0) == Session::Locked &&
              classify(switched, 0, 0) == Session::Locked &&
              classify(switched, 501, 18) == Session::Locked &&
              classify(switched, 501, 19) == Session::Other &&
              classify(takeover, 501, 18) == Session::Other, "loginwindow or takeover");
    testTransitions(sample(Supply::AC, 600));
    s = sample(Supply::AC, 86400);
    s.hw.modeToken = kDefaultMode;
    check(27, s.hw.mode() == 0 && Policy{}.step(s) == Action::None, "disabled on first boot");
    s.hw.modeToken = nextModeToken(s.hw.modeToken, modeForEnabled(true));
    bool never = true;
    for (auto source : {Supply::AC, Supply::Battery}) {
        Policy p;
        s.supply = source;
        s.timeout = timeoutSec(source, {true, 0}, {true, 0});
        for (unsigned i = 0; i < 3; ++i) {
            s.nowMs += 86400000;
            never &= p.step(s) == Action::None && p.state == State::MONITORING && !p.pending.seq;
        }
    }
    check(28, never, "never sleep on either source when enabled");
    s = sample(Supply::Battery, 900);
    s.hw.modeToken = nextModeToken(kDefaultMode, modeForEnabled(true));
    Policy toggle;
    const bool started = toggle.step(s) == Action::Lock;
    const auto stale = toggle.pending;
    s.hw.modeToken = nextModeToken(s.hw.modeToken, modeForEnabled(false));
    check(29, started && s.hw.mode() == 0 && toggle.step(s) == Action::None &&
              toggle.state == State::DISABLED && !toggle.pending.seq, "UI off cancels pending lock");
    s.hw.modeToken = nextModeToken(s.hw.modeToken, modeForEnabled(true));
    s.nowMs += 61000;
    check(30, s.hw.mode() == 2 && stale.modeToken != s.hw.modeToken &&
              toggle.step(s) == Action::Lock, "UI on starts a fresh generation");
    check(31, preferenceMode({}) == 0 && preferenceMode("{}") == 0 &&
              preferenceMode(R"({"other":0})") == 0, "missing file or field");
    check(32, preferenceMode(R"({"mode":0})") == 0 && preferenceMode(" { \"mode\" : 1 }\n") == 1 &&
              preferenceMode(R"({"mode":2})") == 2 && preferenceMode(encodePreference(0)) == 0 &&
              preferenceMode(encodePreference(1)) == 1 && preferenceMode(encodePreference(2)) == 2,
              "persisted off, observe and enforce");
    bool rejected = true;
    for (auto bad : {"{", "{\"mode\":0", "null", R"({"mode":-1})", R"({"mode":3})",
                     R"({"mode":0.5})", R"({"mode":"0"})", R"({"mode":false})",
                     R"({"mode":0,"mode":1})", R"({"mode":0}x)", R"({"mode":01})"})
        rejected &= preferenceMode(bad) == 0;
    check(33, rejected, "corrupt preference falls back to off");
    Policy saver;
    s = sample(Supply::Battery, 299);
    s.session = Session::Locked;
    bool waited = saver.step(s) == Action::None;
    s.hidIdle++;
    s.nowMs += 1000;
    check(34, waited && saver.step(s) == Action::Submit &&
              validate(s.hw, saver.pending, s.nowMs) == Reject::None, "screen saver locked first");

    s.hw.screenOff = true;
    ++s.hw.epoch;
    bool slept = saver.step(s) == Action::None && saver.state == State::SCREEN_OFF;
    s.hw.screenOff = false;
    ++s.hw.epoch;
    s.hw.wakeAge = 0;
    bool woke = saver.step(s) == Action::None && saver.state == State::WAKING;
    s.hw.wakeAge = 299;
    s.nowMs += 299000;
    waited = saver.step(s) == Action::None;
    ++s.hw.wakeAge;
    s.nowMs += 1000;
    check(35, slept && woke && waited && saver.step(s) == Action::Submit &&
              validate(s.hw, saver.pending, s.nowMs) == Reject::None, "locked power-key wake, idle again");

    Policy retry;
    s = sample(Supply::Battery, 300);
    bool claimed = retry.step(s) == Action::Lock;
    s.session = Session::Locked;
    s.uiClaimed = true;
    s.nowMs += 200;
    bool confirmed = retry.step(s) == Action::None && retry.state == State::OFF_PENDING;
    s.nowMs += 200;
    bool submitted = retry.step(s) == Action::Submit;
    const Request first = retry.pending;
    s.uiClaimed = false;
    s.nowMs += 2000;
    bool expired = validate(s.hw, first, s.nowMs) == Reject::Expired;
    s.hw.dp = true;
    bool blocked = retry.step(s) == Action::None;
    s.hw.dp = false;
    s.nowMs += 2000;
    check(36, claimed && confirmed && submitted && expired && blocked &&
              retry.step(s) == Action::Submit && retry.pending.seq > first.seq &&
              validate(s.hw, retry.pending, s.nowMs) == Reject::None, "fresh retry after expired submit and DP busy");
    bool guarded = true;
    for (auto session : {Session::Unknown, Session::Other, Session::Transition}) {
        s.session = session;
        guarded &= Policy{}.step(s) == Action::None;
    }
    s.session = Session::Locked;
    s.clear = false;
    guarded &= Policy{}.step(s) == Action::None;
    s.clear = true;
    s.hw.camera = true;
    guarded &= Policy{}.step(s) == Action::None;
    s.hw.camera = false;
    s.hw.modeToken = 1;
    check(37, guarded && Policy{}.step(s) == Action::WouldOff, "locked and ambiguous session guards");
    s = sample(Supply::Battery, 300);
    auto interval = [&](bool confirming, uint32_t delay, uint32_t leeway) {
        const auto poll = nextPoll(confirming, s);
        return poll.delayMs == delay && poll.leewayMs == leeway;
    };
    check(38, interval(true, 200, 10) && interval(false, 2000, 200), "confirm vs due retry");
    s.hw.screenOff = true;
    s.timeout = 0; // monitor skips PM queries when the panel is off
    check(39, interval(false, 30000, 2000), "deep sleep");
    s.hw.screenOff = false;
    bool backoff = interval(false, 60000, 5000);
    s = sample(Supply::Battery, 299);
    s.hw.modeToken = 0;
    check(40, backoff && interval(false, 60000, 5000), "never and disabled");
    s = sample(Supply::Battery, 299);
    bool adaptive = interval(false, 1000, 100);
    s.hw.wakeAge = 297;
    adaptive &= interval(false, 1500, 150);
    s.hw.inputAge = 284;
    adaptive &= interval(false, 8000, 800);
    s.hidIdle = 120;
    adaptive &= interval(false, 15000, 1500);
    s.timeout = UINT64_MAX;
    check(41, adaptive && interval(false, 15000, 1500), "half remaining including wake and input ages");

    const AwakeJob absent{JobState::Absent, {}}, verified{JobState::Verified, awake};
    DisplayAssertions unloaded{absent};
    check(42, absent.matches(absent) && unloaded.clear(), "unloaded, no assertions");
    unloaded.add(310, 255, display);
    check(43, !unloaded.clear(), "unloaded, no exemption even for former job PID");
    DisplayAssertions loaded{verified};
    bool required = !loaded.clear();
    loaded.add(310, 255, display);
    bool exempted = loaded.clear();
    loaded.add(747, 255, display);
    check(44, required && exempted && !loaded.clear() && verified.matches(verified) &&
              !verified.matches(absent) && !absent.matches(verified) &&
              !verified.matches({JobState::Verified, {310, 999}}) &&
              !DisplayAssertions{}.clear(), "verified -d required, stable job, no other blockers");
    check(45, !cameraBusy(-2) && cameraBusy(0) && cameraBusy(1) &&
              cameraBusy(-1) && cameraBusy(-3), "only a stopped camera permits idle sleep");
    Hardware cover = hw;
    cover.activity = activityToken(123, true, false);
    Request beforeCover = request;
    beforeCover.activity = cover.activity;
    const bool open = validate(cover, beforeCover, 900001) == Reject::None;
    cover.activity = activityToken(123, true, true);
    check(46, open && validate(cover, beforeCover, 900001) == Reject::Input &&
              activityToken(123, false, true) == activityToken(123, false, false) &&
              activityToken(124, true, true) != cover.activity,
              "Hall edges and input invalidate requests, disabled cover does not");

    // A failed sysctl may leave partial data and a shortened length.
    constexpr char status[] = "enable=2 screenOff=0 epoch=7 lastWakeAge=900 dpActive=0 camActive=0 "
                              "lpm=0 inputBusy=0 activity=123 modeToken=6 inputAge=900";
    auto readStatus = [&](int first, int second, bool malformed, int expectedCalls) {
        int calls = 0, delays = 0;
        Hardware result{};
        result.epoch = 99;
        auto read = [&](char *buf, size_t *len) {
            int err = ++calls == 1 ? first : second;
            if (*len < sizeof(status) || buf[0] != 0) return ENOMEM;
            if (err) {
                buf[0] = 'x';
                *len = 1;
                return err;
            }
            memcpy(buf, status, sizeof(status));
            *len = sizeof(status) - (malformed ? 1 : 0);
            return 0;
        };
        bool ok = readHardwareWith(result, read, [&] { ++delays; });
        const bool expected = !(first == EBUSY ? second : first) && !malformed;
        if (calls != expectedCalls || delays != expectedCalls - 1 || ok != expected) return false;
        if (!ok) return result.epoch == 99;
        Policy pending;
        auto v = sample(Supply::Battery, 300);
        if (pending.step(v) != Action::Lock) return false;
        v.nowMs += 200;
        v.hw = result;
        return pending.step(v) == Action::None && pending.state == State::LOCK_PENDING;
    };
    check(47, readStatus(0, 0, false, 1), "no delay on first success");
    check(48, readStatus(EBUSY, 0, false, 2), "fresh retry preserves pending lock");
    check(49, readStatus(EBUSY, EBUSY, false, 2), "persistent busy stops after one retry");
    check(50, readStatus(EIO, 0, false, 1), "no retry on other errors");
    check(51, readStatus(EBUSY, 0, true, 2), "reject unterminated retry without publishing it");

    // 52..75: Lock Screen grace period integration (immediate, timed, never, deep sleep,
    // fail-closed, torn-read/settle window, transient session/readHardware recovery, rollback,
    // dark-timeout wake fallback, poll clamp / nextPollForPolicy, timeouts, intent validation).
    // 52: Unknown / out-of-range / broken clock fails closed to immediate lock.
    {
        bool failClosed = true;
        for (uint64_t badGrace : {kGraceUnknown, kGraceNever + 1, UINT64_MAX - 1}) {
            Policy p;
            Sample g = sample(Supply::Battery, 300);
            g.graceSec = badGrace;
            g.continuousMs = 500000;
            failClosed &= (p.step(g) == Action::Lock && p.lockReason == LockReason::PreOff && !p.graceArmed);
        }
        Policy zeroClock;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 0; // broken continuous clock must fail closed
        failClosed &= (zeroClock.step(g) == Action::Lock && zeroClock.lockReason == LockReason::PreOff);
        check(52, failClosed, "unknown/overflow grace or zero continuous clock fails closed to immediate lock");
    }

    // 53: GracePeriod = Never (INT32_MAX) turns screen off without locking and wakes unlocked even hours later.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = kGraceNever;
        g.continuousMs = 500000;
        bool ok = (p.step(g) == Action::Submit && !p.graceArmed &&
                   validate(g.hw, p.pending, g.nowMs) == Reject::None);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 1000;
        g.continuousMs += 36000000ULL; // 10 hours later
        ok &= (p.step(g) == Action::None && p.state == State::SCREEN_OFF);
        g.hw.screenOff = false;
        ++g.hw.epoch;
        g.hw.wakeAge = 0;
        g.hidIdle = 0;
        ok &= (p.step(g) == Action::None && p.state == State::WAKING);
        check(53, ok, "grace=Never submits screen-off without locking and never locks on wake");
    }

    // 54: Timed grace (300 s) turns screen off without pre-locking and wakes password-free within 300 s.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed &&
                   validate(g.hw, p.pending, g.nowMs) == Reject::None);
        // Duplicate poll during live 500 ms submit window does not re-submit or lock.
        g.nowMs += 100;
        g.continuousMs += 100;
        ok &= (p.step(g) == Action::None && p.graceArmed);
        // Panel turns off.
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 400;
        g.continuousMs += 400;
        ok &= (p.step(g) == Action::None && p.state == State::SCREEN_OFF && p.graceArmed);
        // 299 s elapsed (1 s remaining): still unlocked, poll tightens to 1000 ms.
        g.nowMs += 298500;
        g.continuousMs += 298500;
        ok &= (p.step(g) == Action::None && p.state == State::SCREEN_OFF && p.graceRemainingMs(g) == 1000);
        const PollInterval clamped = clampPollForGrace(nextPoll(false, g), p.graceRemainingMs(g));
        ok &= (clamped.delayMs == 1000 && clamped.leewayMs == 100);
        // User wakes at 299 s -> password-free wake, grace disarmed.
        g.hw.screenOff = false;
        ++g.hw.epoch;
        g.hw.wakeAge = 0;
        g.hidIdle = 0;
        ok &= (p.step(g) == Action::None && p.state == State::WAKING && !p.graceArmed);
        check(54, ok, "timed grace (300s) skips pre-lock, clamps dark poll, and wakes unlocked before expiry");
    }

    // 55: Timed grace expires while screen stays off (awake/AC) -> locks while dark, clears grace on Locked.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        ok &= (p.step(g) == Action::Lock && p.lockReason == LockReason::GraceExpired &&
               p.state == State::GRACE_LOCK_PENDING && p.confirming());
        // UI claims and session transitions to Locked -> grace clears cleanly.
        g.nowMs += 200;
        g.continuousMs += 200;
        g.uiClaimed = true;
        g.session = Session::Locked;
        ok &= (p.step(g) == Action::None && p.state == State::SCREEN_OFF && !p.graceArmed);
        // Waking now stays locked without issuing any second lock.
        g.hw.screenOff = false;
        ++g.hw.epoch;
        g.hw.wakeAge = 0;
        ok &= (p.step(g) == Action::None && p.state == State::WAKING && !p.graceArmed);
        check(55, ok, "timed grace expiring while dark locks immediately and clears on Locked");
    }

    // 56: Deep sleep blind-poll: panel went off & deep-slept 6 min without any dark poll, then woke -> locks once, never loops on unlock.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        // Next poll occurs AFTER deep sleep wake: screenOff=false, epoch=+2, uptime barely moved (+10s), continuousMs moved +360s!
        g.hw.screenOff = false;
        g.hw.epoch += 2;
        g.hw.wakeAge = 0;
        g.hidIdle = 0;
        g.nowMs += 10000;
        g.continuousMs += 360000;
        ok &= (p.step(g) == Action::Lock && p.lockReason == LockReason::GraceExpired &&
               p.state == State::GRACE_LOCK_PENDING);
        // UI locks -> user unlocks back to Desktop on the SAME epoch -> MUST NOT re-lock!
        g.nowMs += 200;
        g.continuousMs += 200;
        g.uiClaimed = true;
        g.session = Session::Locked;
        ok &= (p.step(g) == Action::None && !p.graceArmed);
        g.nowMs += 3000;
        g.continuousMs += 3000;
        g.uiClaimed = false;
        g.session = Session::Desktop;
        ok &= (p.step(g) == Action::None && p.state == State::MONITORING && !p.graceArmed);
        check(56, ok, "deep sleep past grace locks immediately on wake (continuous clock) and never re-locks after unlock");
    }

    // 57: Deep sleep blind-poll WITHIN grace period (<300 s) -> password-free wake.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = false;
        g.hw.epoch += 2;
        g.hw.wakeAge = 0;
        g.hidIdle = 0;
        g.nowMs += 10000;
        g.continuousMs += 120000; // 2 min < 5 min
        ok &= (p.step(g) == Action::None && p.state == State::WAKING && !p.graceArmed);
        check(57, ok, "deep sleep wake within grace period stays unlocked without dark poll");
    }

    // 58: Rejected/expired unlocked Submit (epoch unchanged past kGraceSettleMs) clears graceArmed.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        // Submit expired without panel turning off; user touched screen (hidIdle=0) after settle window.
        g.nowMs += kGraceSettleMs;
        g.continuousMs += kGraceSettleMs;
        g.hidIdle = 0;
        ok &= (p.step(g) == Action::None && !p.graceArmed && p.state == State::MONITORING);
        check(58, ok, "rejected/expired unlocked Submit clears graceArmed without spurious lock");
    }

    // 59: Live tightening of grace period (300 s -> 0 s or unknown) while screen is dark locks immediately.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 5000;
        g.continuousMs += 5000;
        ok &= (p.step(g) == Action::None && p.state == State::SCREEN_OFF);
        g.graceSec = kGraceImmediate;
        g.nowMs += 1000;
        g.continuousMs += 1000;
        ok &= (p.step(g) == Action::Lock && p.lockReason == LockReason::GraceExpired);
        check(59, ok, "tightening grace period to immediate while screen is off locks at once");
    }

    // 60: Backward or zero continuous clock anomaly while dark fails closed and locks.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 1000;
        g.continuousMs = 999000; // went backward
        ok &= (p.step(g) == Action::Lock && p.lockReason == LockReason::GraceExpired);
        check(60, ok, "backward continuous clock during dark grace fails closed");
    }

    // 61: Unclaimed dark grace-expired lock times out after kIntentMs without dark retry storm,
    // stays quiet at 30 s dark poll, and still enforces one wake-time lock on subsequent wake.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        ok &= (p.step(g) == Action::Lock && p.state == State::GRACE_LOCK_PENDING);
        g.nowMs += kIntentMs;
        g.continuousMs += kIntentMs;
        g.uiClaimed = false;
        ok &= (p.step(g) == Action::None && !p.confirming() && p.graceArmed &&
               p.graceDarkLockAttempted && p.state == State::SCREEN_OFF);
        ok &= (p.step(g) == Action::None); // no dark retry storm
        const PollInterval darkPoll = nextPollForPolicy(p, g);
        ok &= (darkPoll.delayMs == 30000 && darkPoll.leewayMs == 2000); // zero dark spin
        // Hours later, waking the panel MUST still issue one wake-time lock (never fail open).
        g.hw.screenOff = false;
        ++g.hw.epoch; // submitEpoch + 2
        g.hw.wakeAge = 0;
        g.hidIdle = 0;
        g.nowMs += 60000;
        g.continuousMs += 3600000;
        ok &= (p.step(g) == Action::Lock && p.lockReason == LockReason::GraceExpired &&
               p.state == State::GRACE_LOCK_PENDING);
        g.uiClaimed = true;
        g.session = Session::Locked;
        g.nowMs += 200;
        g.continuousMs += 200;
        ok &= (p.step(g) == Action::None && !p.graceArmed && p.lastGraceLockSucceeded &&
               p.state == State::WAKING);
        check(61, ok, "unclaimed dark grace lock avoids dark storm and still locks on wake");
    }

    // 62: Torn panel-off read (!screenOff && epoch == submitEpoch + 1) MUST NOT disarm graceArmed.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        // Simulate kernel incrementing gScreenEpoch before gScreenOff = 1 within 500 ms submit window.
        g.nowMs += 50;
        g.continuousMs += 50;
        ++g.hw.epoch; // submitEpoch + 1, still !screenOff
        ok &= (p.step(g) == Action::None && p.graceArmed);
        // Panel finishes turning off and stays dark past grace -> MUST still lock!
        g.hw.screenOff = true;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        ok &= (p.step(g) == Action::Lock && p.lockReason == LockReason::GraceExpired);
        check(62, ok, "torn panel-off read (epoch+1, !screenOff) preserves graceArmed");
    }

    // 63: Session::Transition & Session::Unknown MUST NOT fail open in GRACE_LOCK_PENDING, dark, or wake.
    {
        // 63a: GRACE_LOCK_PENDING stays pending across Transition/Unknown until Locked, then sets lastGraceLockSucceeded.
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        // Transient Transition/Unknown while dark MUST NOT clear graceArmed.
        g.nowMs += 10000;
        g.continuousMs += 10000;
        g.session = Session::Transition;
        ok &= (p.step(g) == Action::None && p.graceArmed);
        g.session = Session::Unknown;
        ok &= (p.step(g) == Action::None && p.graceArmed);
        // Grace expires while Desktop -> enters GRACE_LOCK_PENDING.
        g.session = Session::Desktop;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        ok &= (p.step(g) == Action::Lock && p.state == State::GRACE_LOCK_PENDING);
        // Transition/Unknown during GRACE_LOCK_PENDING MUST keep confirming (do NOT cancel gIntent!).
        g.nowMs += 200;
        g.continuousMs += 200;
        g.uiClaimed = true;
        g.session = Session::Transition;
        ok &= (p.step(g) == Action::None && p.state == State::GRACE_LOCK_PENDING && p.confirming());
        g.nowMs += 200;
        g.continuousMs += 200;
        g.session = Session::Unknown;
        ok &= (p.step(g) == Action::None && p.state == State::GRACE_LOCK_PENDING && p.confirming());
        // Only Session::Locked completes GRACE_LOCK_PENDING and marks lastGraceLockSucceeded.
        g.nowMs += 200;
        g.continuousMs += 200;
        g.session = Session::Locked;
        ok &= (p.step(g) == Action::None && !p.confirming() && !p.graceArmed && p.lastGraceLockSucceeded);

        // 63b: Deep-sleep wake with transient Transition/Unknown MUST wait and then lock once Desktop resolves.
        Policy w;
        Sample wg = sample(Supply::Battery, 300);
        wg.graceSec = 300;
        wg.continuousMs = 1000000;
        ok &= (w.step(wg) == Action::Submit && w.graceArmed);
        wg.hw.screenOff = false;
        wg.hw.epoch += 2;
        wg.hw.wakeAge = 0;
        wg.hidIdle = 0;
        wg.nowMs += 10000;
        wg.continuousMs += 360000; // expired during deep sleep
        wg.session = Session::Unknown;
        ok &= (w.step(wg) == Action::None && w.graceArmed && w.graceWakeWaitMs != 0);
        wg.nowMs += 200;
        wg.continuousMs += 200;
        wg.session = Session::Transition;
        ok &= (w.step(wg) == Action::None && w.graceArmed);
        wg.nowMs += 200;
        wg.continuousMs += 200;
        wg.session = Session::Desktop;
        ok &= (w.step(wg) == Action::Lock && w.lockReason == LockReason::GraceExpired &&
               w.state == State::GRACE_LOCK_PENDING);
        check(63, ok, "Transition/Unknown never fail open in dark, wake, or GRACE_LOCK_PENDING");
    }

    // 64: Session::Other while dark clears grace; dark expired + Unknown backs off poll (no 5 Hz spin).
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        g.session = Session::Unknown;
        ok &= (p.step(g) == Action::None && p.graceArmed && p.graceRemainingMs(g) == 0);
        const PollInterval backedOff = clampPollForGrace(nextPoll(false, g), p.graceRemainingMs(g), false);
        ok &= (backedOff.delayMs == 2000 && backedOff.leewayMs == 200);
        g.session = Session::Other;
        ok &= (p.step(g) == Action::None && !p.graceArmed && p.state == State::SCREEN_OFF);
        check(64, ok, "Session::Other clears dark grace and dark Unknown backs off to 2s");
    }

    // 65: cancelSubmit() and resetAll() roll back graceArmed cleanly; mode disable/token change clears grace.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        p.cancelSubmit();
        ok &= (!p.graceArmed && p.pending.issuedMs == 0 && p.lockReason == LockReason::None);
        ok &= (p.step(g) == Action::Submit && p.graceArmed);
        p.resetAll(State::DISABLED);
        ok &= (!p.graceArmed && p.state == State::DISABLED && p.lockReason == LockReason::None);
        // Mode token change while GRACE_LOCK_PENDING clears grace.
        ok &= (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        ok &= (p.step(g) == Action::Lock && p.state == State::GRACE_LOCK_PENDING);
        g.hw.modeToken += 4;
        g.nowMs += 200;
        g.continuousMs += 200;
        ok &= (p.step(g) == Action::None && !p.graceArmed && p.state == State::BLOCKED && !p.lastGraceLockSucceeded);
        check(65, ok, "cancelSubmit/resetAll/modeToken change roll back grace cleanly");
    }

    // 66: clampPollForGrace boundary cases (0, <200, mid, >=base, UINT64_MAX).
    {
        const PollInterval base{30000, 2000};
        const auto cInf = clampPollForGrace(base, UINT64_MAX, true);
        const auto cBig = clampPollForGrace(base, 45000, true);
        const auto cZeroResolved = clampPollForGrace(base, 0, true);
        const auto cZeroUnresolved = clampPollForGrace(base, 0, false);
        const auto cTiny = clampPollForGrace(base, 50, true);
        const auto cMid = clampPollForGrace(base, 5000, true);
        const bool ok = (cInf.delayMs == 30000 && cBig.delayMs == 30000 &&
                         cZeroResolved.delayMs == 200 && cZeroResolved.leewayMs == 20 &&
                         cZeroUnresolved.delayMs == 2000 && cZeroUnresolved.leewayMs == 200 &&
                         cTiny.delayMs == 200 && cTiny.leewayMs == 20 &&
                         cMid.delayMs == 5000 && cMid.leewayMs == 500);
        check(66, ok, "clampPollForGrace boundary cases");
    }

    // 67..69: Single-source validateIdleLockIntent (pre-off vs grace-expired acceptance and rejections).
    {
        Hardware h = hw;
        h.screenOff = false;
        LockIntentValidation pre{h, 10000, h.modeToken, h.epoch, h.activity, 10500, 5, false, true, true};
        bool ok67 = validateIdleLockIntent(pre);
        // Pre-off rejects screenOff, low idle, epoch mismatch, activity mismatch, expired/future seq.
        {
            auto x = pre; x.hw.screenOff = true; ok67 &= !validateIdleLockIntent(x);
            x = pre; x.hidIdleSec = 1; ok67 &= !validateIdleLockIntent(x);
            x = pre; x.hidIdleValid = false; ok67 &= !validateIdleLockIntent(x);
            x = pre; x.hw.epoch += 1; ok67 &= !validateIdleLockIntent(x);
            x = pre; x.hw.activity += 1; ok67 &= !validateIdleLockIntent(x);
            x = pre; x.nowMs = x.intentSeq + kIntentMs; ok67 &= !validateIdleLockIntent(x);
            x = pre; x.nowMs = x.intentSeq - 1; ok67 &= !validateIdleLockIntent(x);
            x = pre; x.sessionReady = false; ok67 &= !validateIdleLockIntent(x);
        }
        check(67, ok67, "validateIdleLockIntent strict pre-off checks");

        // Grace-expired accepts still-dark (screenOff=true, epoch) and immediate wake edge (epoch+1, idle=0).
        Hardware dark = hw;
        dark.screenOff = true;
        dark.epoch = 8;
        LockIntentValidation ge{dark, 20000, dark.modeToken, 8, dark.activity, 20500, 0, true, false, true};
        bool ok68 = validateIdleLockIntent(ge);
        ge.hw.screenOff = false;
        ge.hw.epoch = 9; // woke up right as grace-expired lock fired
        ge.hw.activity += 1;
        ok68 &= validateIdleLockIntent(ge);
        check(68, ok68, "validateIdleLockIntent accepts grace-expired dark and +1 wake edge");

        // Grace-expired rejects epoch-1, epoch+2, UINT64_MAX wrap, wrong mode/modeToken, expired seq.
        bool ok69 = true;
        {
            auto x = ge; x.hw.epoch = 7; ok69 &= !validateIdleLockIntent(x);
            x = ge; x.hw.epoch = 10; ok69 &= !validateIdleLockIntent(x);
            x = ge; x.intentEpoch = UINT64_MAX; x.hw.epoch = 0; ok69 &= !validateIdleLockIntent(x);
            x = ge; x.hw.modeToken = 5; ok69 &= !validateIdleLockIntent(x); // mode 1
            x = ge; x.hw.modeToken = dark.modeToken + 4; ok69 &= !validateIdleLockIntent(x);
            x = ge; x.nowMs = x.intentSeq + kIntentMs; ok69 &= !validateIdleLockIntent(x);
        }
        check(69, ok69, "validateIdleLockIntent rejects stale/out-of-window grace-expired intents");
    }

    // 70: Settle window survives sample latency past pending.ttlMs (505 ms), torn epoch+1 (600 ms),
    // and transient stop(BLOCKED) without disarming graceArmed or re-submitting.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        // Stale sample taken at +485 ms finishes poll I/O at +505 ms (past 500 ms kernel TTL).
        g.nowMs += 505;
        g.continuousMs += 505;
        ok &= (p.step(g) == Action::None && p.graceArmed);
        // Transient readHardware failure calls stop(BLOCKED) (zeroing pending) while still settling.
        p.stop(State::BLOCKED);
        ok &= (p.graceArmed && p.pending.issuedMs == 0);
        // Torn read (epoch == submitEpoch + 1, !screenOff) at +600 ms still preserves graceArmed.
        g.nowMs += 95;
        g.continuousMs += 95;
        ++g.hw.epoch;
        ok &= (p.step(g) == Action::None && p.graceArmed);
        // Panel finishes turning off and stays dark past grace -> locks cleanly!
        g.hw.screenOff = true;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        ok &= (p.step(g) == Action::Lock && p.lockReason == LockReason::GraceExpired);
        check(70, ok, "grace settle window survives >500ms sample latency, stop(), and torn epoch+1");
    }

    // 71: Transient !readHardware (stop(BLOCKED)) during GRACE_LOCK_PENDING preserves graceArmed:
    // retries lock if still Desktop, or clears cleanly without duplicate lock if already Locked.
    {
        // 71a: Still Desktop after readHardware recovers -> retries Action::Lock (never fails open).
        Policy p1;
        Sample g1 = sample(Supply::Battery, 300);
        g1.graceSec = 300;
        g1.continuousMs = 1000000;
        bool ok = (p1.step(g1) == Action::Submit && p1.graceArmed);
        g1.hw.screenOff = true;
        ++g1.hw.epoch;
        g1.nowMs += 300000;
        g1.continuousMs += 300000;
        ok &= (p1.step(g1) == Action::Lock && p1.state == State::GRACE_LOCK_PENDING);
        p1.stop(State::BLOCKED); // transient !readHardware
        g1.nowMs += 2000;
        g1.continuousMs += 2000;
        ok &= (p1.graceArmed && p1.step(g1) == Action::Lock && p1.state == State::GRACE_LOCK_PENDING);

        // 71b: Already Locked when readHardware recovers -> disarms cleanly with zero duplicate lock.
        Policy p2;
        Sample g2 = sample(Supply::Battery, 300);
        g2.graceSec = 300;
        g2.continuousMs = 1000000;
        ok &= (p2.step(g2) == Action::Submit && p2.graceArmed);
        g2.hw.screenOff = true;
        ++g2.hw.epoch;
        g2.nowMs += 300000;
        g2.continuousMs += 300000;
        ok &= (p2.step(g2) == Action::Lock && p2.state == State::GRACE_LOCK_PENDING);
        p2.stop(State::BLOCKED);
        g2.nowMs += 2000;
        g2.continuousMs += 2000;
        g2.session = Session::Locked;
        ok &= (p2.step(g2) == Action::None && !p2.graceArmed && p2.state == State::SCREEN_OFF);
        check(71, ok, "transient readHardware failure in GRACE_LOCK_PENDING retries if Desktop, clears if Locked");
    }

    // 72: Claimed dark GRACE_LOCK_PENDING waits past kIntentMs (2 s), aborts dark wait at kLockMs (8 s)
    // without dark storm, preserves wake-time lock, and disarms cleanly if the wake lock itself times out.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        ok &= (p.step(g) == Action::Lock && p.state == State::GRACE_LOCK_PENDING);
        g.uiClaimed = true;
        g.nowMs += kIntentMs + 1000; // 3 s > kIntentMs, still < kLockMs -> keep waiting
        g.continuousMs += kIntentMs + 1000;
        ok &= (p.step(g) == Action::None && p.state == State::GRACE_LOCK_PENDING && p.confirming());
        g.nowMs += (kLockMs - kIntentMs - 1000); // reaches exact kLockMs (8 s) -> end dark wait, keep wake fallback
        g.continuousMs += (kLockMs - kIntentMs - 1000);
        ok &= (p.step(g) == Action::None && !p.confirming() && p.graceArmed &&
               p.graceDarkLockAttempted && !p.lastGraceLockSucceeded && p.state == State::SCREEN_OFF);
        ok &= (p.step(g) == Action::None); // no dark retry storm
        // Late Session::Locked while still dark disarms cleanly.
        Policy pLate = p;
        Sample gLate = g;
        gLate.session = Session::Locked;
        ok &= (pLate.step(gLate) == Action::None && !pLate.graceArmed && pLate.state == State::SCREEN_OFF);
        // Waking still gets one wake-time lock; if that wake-time lock also times out, disarm with zero wake storm.
        g.hw.screenOff = false;
        ++g.hw.epoch;
        g.hw.wakeAge = 0;
        g.hidIdle = 0;
        g.uiClaimed = false;
        g.nowMs += 10000;
        g.continuousMs += 10000;
        ok &= (p.step(g) == Action::Lock && p.state == State::GRACE_LOCK_PENDING);
        g.nowMs += kIntentMs;
        g.continuousMs += kIntentMs;
        ok &= (p.step(g) == Action::None && !p.confirming() && !p.graceArmed && p.state == State::BLOCKED);
        ok &= (p.step(g) == Action::None); // no wake retry storm
        check(72, ok, "claimed dark GRACE_LOCK_PENDING holds to kLockMs, recovers on wake, and disarms if wake lock times out");
    }

    // 73: Persistent Unknown/Transition on wake holds until kLockMs (8 s), then aborts cleanly.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = false;
        g.hw.epoch += 2;
        g.hw.wakeAge = 0;
        g.hidIdle = 0;
        g.nowMs += 10000;
        g.continuousMs += 360000;
        g.session = Session::Unknown;
        ok &= (p.step(g) == Action::None && p.graceArmed && p.state == State::WAKING && p.graceWakeWaitMs != 0);
        g.nowMs += kLockMs - 1;
        g.continuousMs += kLockMs - 1;
        g.session = Session::Transition;
        ok &= (p.step(g) == Action::None && p.graceArmed && p.state == State::WAKING);
        g.nowMs += 1; // exact kLockMs -> abort cleanly
        g.continuousMs += 1;
        ok &= (p.step(g) == Action::None && !p.graceArmed && p.state == State::BLOCKED);
        check(73, ok, "persistent wake Unknown/Transition aborts cleanly at kLockMs");
    }

    // 74: nextPollForPolicy clamps interrupted-Submit settle window (no 15-60 s stale graceArmed),
    // preserves {200, 10} during confirming/wake-wait, and backs off unresolved dark expiry to 2 s.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 5;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        // User touches screen at +500 ms (idle=0, timeout=0) while kernel rejected Submit async.
        g.nowMs += 500;
        g.continuousMs += 500;
        g.hidIdle = 0;
        g.timeout = 0;
        ok &= (p.step(g) == Action::None && p.graceArmed);
        const PollInterval settlePoll = nextPollForPolicy(p, g);
        ok &= (settlePoll.delayMs == 1500 && settlePoll.leewayMs == 150);
        // Advance past kGraceSettleMs -> graceArmed disarms cleanly instead of lingering 60 s.
        g.nowMs += 1500;
        g.continuousMs += 1500;
        ok &= (p.step(g) == Action::None && !p.graceArmed && p.state == State::MONITORING);
        const PollInterval idlePoll = nextPollForPolicy(p, g);
        ok &= (idlePoll.delayMs == 60000 && idlePoll.leewayMs == 5000);

        // Confirming (GRACE_LOCK_PENDING while dark) keeps exact {200, 10} leeway.
        Policy c;
        Sample cg = sample(Supply::Battery, 300);
        cg.graceSec = 300;
        cg.continuousMs = 1000000;
        ok &= (c.step(cg) == Action::Submit);
        cg.hw.screenOff = true;
        ++cg.hw.epoch;
        cg.nowMs += 300000;
        cg.continuousMs += 300000;
        ok &= (c.step(cg) == Action::Lock && c.state == State::GRACE_LOCK_PENDING);
        const PollInterval confPoll = nextPollForPolicy(c, cg);
        ok &= (confPoll.delayMs == 200 && confPoll.leewayMs == 10);

        // Wake-wait (Unknown on wake) uses {200, 10}.
        Policy w;
        Sample wg = sample(Supply::Battery, 300);
        wg.graceSec = 300;
        wg.continuousMs = 1000000;
        ok &= (w.step(wg) == Action::Submit);
        wg.hw.screenOff = false;
        wg.hw.epoch += 2;
        wg.hw.wakeAge = 0;
        wg.hidIdle = 0;
        wg.nowMs += 10000;
        wg.continuousMs += 360000;
        wg.session = Session::Unknown;
        ok &= (w.step(wg) == Action::None && w.graceWakeWaitMs != 0);
        const PollInterval wakePoll = nextPollForPolicy(w, wg);
        ok &= (wakePoll.delayMs == 200 && wakePoll.leewayMs == 10);
        check(74, ok, "nextPollForPolicy clamps settle window and preserves confirming/wake-wait intervals");
    }

    // 75: Dark-to-wake-edge GRACE_LOCK_PENDING timeout keeps graceArmed, polls at 200 ms, and
    // issues a fresh wake-time lock; clampPollForGrace never widens a sub-200 ms base interval.
    {
        Policy p;
        Sample g = sample(Supply::Battery, 300);
        g.graceSec = 300;
        g.continuousMs = 1000000;
        bool ok = (p.step(g) == Action::Submit && p.graceArmed);
        g.hw.screenOff = true;
        ++g.hw.epoch;
        g.nowMs += 300000;
        g.continuousMs += 300000;
        ok &= (p.step(g) == Action::Lock && p.state == State::GRACE_LOCK_PENDING);
        // User wakes the panel right as the dark intent hits kIntentMs unclaimed.
        g.hw.screenOff = false;
        ++g.hw.epoch; // submitEpoch + 2
        g.hw.wakeAge = 0;
        g.hidIdle = 0;
        g.uiClaimed = false;
        g.nowMs += kIntentMs;
        g.continuousMs += kIntentMs;
        ok &= (p.step(g) == Action::None && !p.confirming() && p.graceArmed &&
               p.graceDarkLockAttempted && p.state == State::WAKING);
        const PollInterval edgePoll = nextPollForPolicy(p, g);
        ok &= (edgePoll.delayMs == 200 && edgePoll.leewayMs == 10);
        // Next 200 ms poll issues the fresh wake-time lock immediately.
        g.nowMs += 200;
        g.continuousMs += 200;
        ok &= (p.step(g) == Action::Lock && p.lockReason == LockReason::GraceExpired &&
               p.state == State::GRACE_LOCK_PENDING);
        // Monotonicity guard in clampPollForGrace for sub-200 ms base intervals.
        const PollInterval narrow = clampPollForGrace({100, 10}, 50, true);
        ok &= (narrow.delayMs == 100 && narrow.leewayMs == 10);
        check(75, ok, "dark-to-wake-edge timeout schedules 200 ms wake lock and clampPollForGrace is monotonic");
    }

    printf("idle_display_host_test: %d/75 passed\n", 75 - failures);
    return failures ? 1 : 0;
}

} // namespace idle_display_tests
