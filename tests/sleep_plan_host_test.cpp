// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515SleepPlan.h: which plan for a deep sleep may still be carried out when the cores go off.
// The rule it checks comes from the hardware, not from the header: a lit display never loses its rail or the memory's bandwidth, and a
// display whose rail goes was stored and switched off before. (Seen on the tablet 2026-12-23: the rail taken from a running display restarted it.)
#include "../board/opd2515/package/Opd2515SleepPlan.h"
#include "../board/opd2515/package/Opd2515PmicIrq.h"
#include "../board/opd2515/package/Opd2515PmicIrqProto.h"

#include <cstdio>
#include <initializer_list>

using namespace opd2515_sleep;

static int gFail = 0;
#define EXPECT_EQ(a, b) do { \
    const long long _a = static_cast<long long>(a), _b = static_cast<long long>(b); \
    if (_a != _b) { std::fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _a, #b, _b); ++gFail; } \
} while (0)

// Run the actual last-core callbacks with a held GPIO, a missing IRQ,
// concurrent wake sources and an expiring AOD clock.
namespace sleep_test {
static SuspendMode gSuspendMode;
static uint32_t gPollNo, gPollMs, gScreenWanted, gCut, gCutRow, gCharging, gWaking;
static int32_t gPinWaits;
static uint32_t gAlarmS, gDeepWaits, gDeepRefused, gDown = 1, gUfsGroups = 1, gVideoRest = 1, gDepthNow = 3;
static int gPollSays, gGpuRc, gAlarmRc, gVotesRc, gParkRc, gDispRc[2], gUfsRc[2], gDeepLastErr;
static int votes, deadlines, suspends, suspendRc, modeChanges, video, tap, button, pin;
static bool armed = true, low, clockOver, cleanupPending, readPending;
static uint32_t coverSample = 1;
static unsigned minutes;
static unsigned snapshots, pulses;
constexpr uint32_t kPollMs = 100, kDepthMax = 3, kPsciSuspend = 1, kPsciSetMode = 2, kStates[] = {0, 4, 0x1000054, 0x200b354};
constexpr int kSaysAgain = 6;
struct Drain {} gDrain;
static int gModeBefore;
static void guardArm() {}
static void drainSample() {}
static int opd2515_gpu_sleep_vote() { return 0; }
static int opd2515_pmic_alarm(uint32_t) { return 0; }
static bool othersRest() { return true; }
static void opd2515_buttons_sleep_begin() {}
static int opd2515_buttons_sleep_pending() { return 0; }
static int opd2515_buttons_sleep_poll() { return button; }
static void readModes(int) {}
static int opd2515_plug_or_cover_pending() { return pin; }
static int opd2515_cover_should_wake() {
    return opd2515_pmic_irq::coverOpenForWake(coverSample) ? OpdPmicCover : OpdPmicNone;
}
static int opd2515_tap_cleanup_pending() { return cleanupPending; }
static int opd2515_tap_read_pending() { return readPending; }
static int opd2515_tap_should_wake() { return armed ? OpdPmicTap : OpdPmicNone; }
static int opd2515_tap_line_low() { return low; }
static void opd2515_tap_sleep_snapshot(int after) { EXPECT_EQ(after, 0); ++snapshots; }
static void opd2515_tap_resume_pulse() { ++pulses; }
static int opd2515_touch_tap_pending() { return tap; }
static uint32_t opd2515_dpu_rest_state() { return kPanelRests | kDisplayOff; }
static int armcpu_sleep_register_poll(int (*)(), uint32_t) { return 0; }
static int opd2515_ufs_park(uint32_t) { return 0; }
static int opd2515_video_powered() { return video; }
static int opd2515_rpmh_sleep_votes_write() { ++votes; return 1; }
static uint64_t nowTicks() { return 0; }
static void clockMinute() { ++minutes; }
static int opd2515_aod_sleep_over() { return clockOver; }
static void tellNextWake() { ++deadlines; }
static int32_t psci(uint32_t fn, uint64_t state) {
    if (fn == kPsciSetMode) { ++modeChanges; return 0; }
    EXPECT_EQ(fn, kPsciSuspend);
    EXPECT_EQ(state, kStates[gDepthNow]);
    ++suspends;
    return suspendRc;
}
#define OPD2515_SLEEP_PLAN_HOST_TEST
#include "../board/opd2515/package/Opd2515Sleep.cpp"
#undef OPD2515_SLEEP_PLAN_HOST_TEST

static void testCleanupBlocksSuspend() {
    votes = modeChanges = deadlines = suspends = 0;
    tap = pin = 0;
    armed = false;
    cleanupPending = true;
    for (uint32_t depth : {1u, 2u, 3u}) {
        gDepthNow = depth;
        prepare();
        EXPECT_EQ(gCut, kSomebodyWaits);
        EXPECT_EQ(gPinWaits, OpdPmicNone);
        EXPECT_EQ(gVotesRc, 0);
        EXPECT_EQ(deepWait(), 0);
        EXPECT_EQ(poll(), kSaysAgain);
        EXPECT_EQ(gPollSays, kSaysAgain);
    }
    EXPECT_EQ(votes, 0);
    EXPECT_EQ(modeChanges, 0);
    EXPECT_EQ(deadlines, 0);
    EXPECT_EQ(suspends, 0);
    button = OpdPmicPowerKey;
    EXPECT_EQ(poll(), OpdPmicPowerKey);
    button = 0;
    cleanupPending = false;
    prepare();
    EXPECT_EQ(gCut, kAsPlanned);
    EXPECT_EQ(votes, 1);
    // Re-check at the actual suspend boundary, even after a clean prepare.
    cleanupPending = true;
    EXPECT_EQ(deepWait(), 0);
    EXPECT_EQ(suspends, 0);
    EXPECT_EQ(poll(), kSaysAgain);
    cleanupPending = false;
    prepare();
    EXPECT_EQ(poll(), 0);
    EXPECT_EQ(deepWait(), 1);
    EXPECT_EQ(suspends, 1);
    armed = true;
}

static void testReadBlocksSuspend() {
    // SPI routing has been restored, but the touch thread may still need
    // to read GEST and dispatch the wake. No edge is required for a retry.
    armed = cleanupPending = false;
    tap = pin = 0;
    for (bool heldLow : {false, true}) {
        low = heldLow;
        votes = suspends = 0;
        readPending = true;
        prepare();
        EXPECT_EQ(gCut, kSomebodyWaits);
        EXPECT_EQ(gPinWaits, OpdPmicNone);
        EXPECT_EQ(votes, 0);
        EXPECT_EQ(poll(), kSaysAgain);
        EXPECT_EQ(deepWait(), 0);
        EXPECT_EQ(suspends, 0);
        readPending = false;
        prepare();
        EXPECT_EQ(gCut, kAsPlanned);
        EXPECT_EQ(votes, 1);
        readPending = true; // the last check must also guard an existing plan
        EXPECT_EQ(deepWait(), 0);
        EXPECT_EQ(poll(), kSaysAgain);
        readPending = false;
        prepare();
        EXPECT_EQ(poll(), 0);
        EXPECT_EQ(deepWait(), 1);
        EXPECT_EQ(suspends, 1);
    }
    low = false;
    armed = true;
}

static void testCoverRevalidation() {
    armed = true;
    low = false;
    tap = 0;
    pin = OpdPmicCover;
    for (uint32_t sample : {0u, UINT32_MAX}) {
        prepare();
        EXPECT_EQ(gPinWaits, OpdPmicCover);
        coverSample = sample;
        const int source = poll();
        EXPECT_EQ(source, kSaysAgain);
        EXPECT_EQ(gPinWaits, OpdPmicNone);
        EXPECT_EQ(gPollSays, kSaysAgain);
        const auto wake = wakeOf(true, false, source == kSaysAgain ? Reason::kAgain : Reason::kKey);
        EXPECT_EQ(wake.active, false);
        EXPECT_EQ(wake.screen, false);
        coverSample = 1;
        EXPECT_EQ(poll(), kSaysAgain); // the stale edge cannot be reused
    }
    prepare();
    EXPECT_EQ(poll(), OpdPmicCover);
    prepare();
    coverSample = 0;
    tap = 1;
    EXPECT_EQ(poll(), OpdPmicTap);
    EXPECT_EQ(gPinWaits, OpdPmicNone);
    tap = pin = 0;
    coverSample = 1;
}

static void testCallbacks() {
    gGpuRc = 1;
    video = 1;
    prepare();
    EXPECT_EQ(gGpuRc, 0);
    EXPECT_EQ(gAlarmRc, 1);
    EXPECT_EQ(gCut, kPartRefused);
    EXPECT_EQ(votes, 0);
    video = 0;
    gAlarmS = 60;
    prepare();
    EXPECT_EQ(gAlarmRc, 0);
    EXPECT_EQ(gCut, kAsPlanned);
    EXPECT_EQ(votes, 1);
    EXPECT_EQ(deepWait(), 1);
    EXPECT_EQ(suspends, 1);
    EXPECT_EQ(deadlines, 1);
    suspendRc = -3;  // PSCI_DENIED
    EXPECT_EQ(deepWait(), 0);
    EXPECT_EQ(gDeepLastErr, -3);
    EXPECT_EQ(gDeepRefused, 1);
    EXPECT_EQ(gDeepWaits, 1);
    suspendRc = 0;
    clockOver = true;
    EXPECT_EQ(deepWait(), 0);
    EXPECT_EQ(minutes, 3);
    EXPECT_EQ(suspends, 2);
    EXPECT_EQ(deadlines, 2);
    EXPECT_EQ(poll(), kSaysAgain);
    clockOver = false;
    tap = 1;
    prepare();
    EXPECT_EQ(gCut, kSomebodyWaits);
    EXPECT_EQ(poll(), OpdPmicTap);
    EXPECT_EQ(gPollSays, OpdPmicTap);
    button = OpdPmicPowerKey;
    EXPECT_EQ(poll(), OpdPmicPowerKey);
    EXPECT_EQ(gPollSays, OpdPmicPowerKey);
    button = 0;
    for (int source : {OpdPmicPlug, OpdPmicCover}) {
        pin = source;
        prepare();
        EXPECT_EQ(gPollSays, 0);
        EXPECT_EQ(gCut, kSomebodyWaits);
        EXPECT_EQ(poll(), source);
        EXPECT_EQ(gPollSays, source);
        gScreenWanted = 1;
        EXPECT_EQ(poll(), OpdPmicPowerKey);
        gScreenWanted = 0;
    }
    EXPECT_EQ(votes, 1);
    pin = tap = 0;
    // #292: no new ISR hit while the controller holds GPIO55 low.
    low = true;
    snapshots = 0;
    prepare();
    EXPECT_EQ(snapshots, 1);
    EXPECT_EQ(gCut, kSomebodyWaits);
    EXPECT_EQ(votes, 1);
    EXPECT_EQ(poll(), OpdPmicTap);
    low = false;
    prepare();
    EXPECT_EQ(gCut, kAsPlanned);
    EXPECT_EQ(poll(), 0);
    low = true;
    clockOver = true;
    EXPECT_EQ(poll(), OpdPmicTap);
    clockOver = false;
    EXPECT_EQ(gPollSays, OpdPmicTap);
    resumeTap(false);   // simultaneous wake from a different source
    EXPECT_EQ(pulses, 1);
    low = false;
    resumeTap(false);
    EXPECT_EQ(pulses, 1);
    resumeTap(true);    // GPIO returned high but ArmCpu saw the wake SPI
    EXPECT_EQ(pulses, 2);
    tap = 1;
    EXPECT_EQ(poll(), OpdPmicTap);
    armed = false;
    low = true;
    resumeTap(true);
    EXPECT_EQ(pulses, 2);
    prepare();
    EXPECT_EQ(gCut, kAsPlanned);
    EXPECT_EQ(poll(), 0);
}
} // namespace sleep_test

// The tablet as the steps of a sleep see it.
struct Tablet {
    bool down = false, wanted = false, panelRests = false, displayOff = false, restarted = false;
    int stored = 1;
    void screenOff() { panelRests = true; }
    void goDown(bool refuse = false) {
        down = true;
        stored = refuse ? -3 : panelRests ? 0 : -3;
        displayOff = stored == 0;
    }
    void displayBack() { displayOff = false; }
    // The driver before this change: the key lit the panel at once, and the votes went out as planned.
    void keyBefore() { displayBack(); panelRests = false; }
    void key() { if (down) wanted = true; else { displayBack(); panelRests = false; } }
    void late() { down = false; displayBack(); }   // comeUp() by the late check
    uint32_t state() const { return (panelRests ? kPanelRests : 0u) | (displayOff ? kDisplayOff : 0u); }
    void coresOff(bool looksAgain) {
        const Cut cut = looksAgain ? cutOf(down, wanted, state(), stored, false) : kAsPlanned;
        const bool votes = cut == kAsPlanned, rail = votes && stored == 0;
        if (votes && !panelRests) restarted = true;      // no bandwidth for a picture that is shown
        if (rail && !displayOff) restarted = true;       // the rail under a running display
    }
};

static void testPlanIsLookedAtAgain() {
    for (int how = 0; how < 2; ++how) {
        const bool now = how == 1;
        { Tablet t; t.screenOff(); t.goDown(); t.coresOff(now); EXPECT_EQ(t.restarted, false); }
        { Tablet t; t.screenOff(); t.goDown(); if (now) t.key(); else t.keyBefore(); t.coresOff(now); EXPECT_EQ(t.restarted, !now); }
        { Tablet t; t.screenOff(); t.goDown(); t.late(); t.coresOff(now); EXPECT_EQ(t.restarted, !now); }
        { Tablet t; t.goDown(); t.coresOff(now); EXPECT_EQ(t.restarted, !now); }                       // the panel never slept
        { Tablet t; t.screenOff(); t.goDown(true); t.coresOff(now); EXPECT_EQ(t.restarted, false); }   // refused: the rail stays, the rest goes
    }
    // whatever happened before: never votes with a lit panel, never the rail under a display that is on
    for (uint32_t bits = 0; bits < 16u; ++bits) {
        for (int stored : {0, 1, -3, -4, -5, -6}) {
            const uint32_t display = bits & 3u;
            if (cutOf((bits & 4u) != 0u, (bits & 8u) != 0u, display, stored, false) != kAsPlanned) continue;
            EXPECT_EQ(display & kPanelRests, kPanelRests);
            if (stored == 0) EXPECT_EQ(display & kDisplayOff, kDisplayOff);
            EXPECT_EQ(bits & 12u, 4u);
        }
    }
}

// A session that does not end keeps the charger's input: its thread must not wait for hours, whatever else is ready.
static void testChargingDoesNotEnd() {
    EXPECT_EQ(cutOf(true, false, kPanelRests | kDisplayOff, 0, true), kPartRefused);
    EXPECT_EQ(cutOf(true, true, kPanelRests | kDisplayOff, 0, true), kSomebodyWaits);
    EXPECT_EQ(cutOf(true, false, 0u, 0, true), kDisplayRestless);
    EXPECT_EQ(again(kPartRefused, 0, limitMs(0)), true);
}

// Sleep chosen from the menu with the screen on: WindowServer blanks it 74 to 83 ms after the announcement (log of the tablet), and the display
// driver's answer to a blanking, a key and a nudge of the pointer, used to end the sleep there. The touch driver's 45 s "somebody is there" did it
// 1376 ms after the announcement; macOS waits up to 30 s for its programs.
static void testBlankingOnTheWay() {
    for (uint64_t ms : {0ull, 46ull, 83ull, 30000ull}) EXPECT_EQ(wakesBlankScreen(true, false, ms), false);
    EXPECT_EQ(onItsWay(1376u), true);
    EXPECT_EQ(onItsWay(30000u), true);
    EXPECT_EQ(onItsWay(~0ull), false);
    EXPECT_EQ(wakesBlankScreen(true, false, ~0ull), true);      // the display timeout: as before
    EXPECT_EQ(wakesBlankScreen(true, false, 60000u), true);     // an announcement nothing came of
    EXPECT_EQ(wakesBlankScreen(true, true, ~0ull), false);      // off by the key
    EXPECT_EQ(wakesBlankScreen(false, false, ~0ull), false);    // `fb autowake 0`
}

static void testSomebodyWaits() {
    EXPECT_EQ(cutOf(true, true, kPanelRests | kDisplayOff, 0, false), kSomebodyWaits);
    EXPECT_EQ(cutOf(false, true, 0u, 0, false), kSomebodyWaits);
    const Wake w = wakeOf(true, true, Reason::kAgain);   // the request came while it went down, whatever ended the sleep
    EXPECT_EQ(w.active, true);
    EXPECT_EQ(w.screen, true);
    const Wake c = wakeOf(false, true, Reason::kNone);   // the sleep was cancelled
    EXPECT_EQ(c.active, true);
    EXPECT_EQ(c.screen, true);
}

static void testShallowSleepsGetRarer() {
    // eight hours in which some part refuses every time: at most a dozen wakes, and the first try comes after a minute
    uint32_t row = 0, wakes = 0;
    unsigned long long ms = 0;
    while (ms < 8ull * 3600 * 1000) {
        EXPECT_EQ(again(kPartRefused, row, limitMs(row) - 1u), false);
        EXPECT_EQ(again(kPartRefused, row, limitMs(row)), true);
        ms += limitMs(row);
        row = nextRow(row, kPartRefused, Reason::kAgain);
        ++wakes;
    }
    EXPECT_EQ(limitMs(0), 60000);
    EXPECT_EQ(wakes <= 14u, true);
    EXPECT_EQ(limitMs(1000), 64 * 60000);
    EXPECT_EQ(nextRow(5, kPartRefused, Reason::kKey), 0);
    EXPECT_EQ(nextRow(5, kAsPlanned, Reason::kTimerLongest), 0);
    EXPECT_EQ(again(kAsPlanned, 0, ~0u), false);   // a deep sleep is not ended by this
}

static void testWhoWakesIt() {
    EXPECT_EQ(wakeOf(true, false, Reason::kKey).active, true);
    EXPECT_EQ(wakeOf(true, false, Reason::kKey).screen, true);
    EXPECT_EQ(wakeOf(true, false, Reason::kTimerLongest).active, false);   // it used to stay awake in the dark
    EXPECT_EQ(wakeOf(true, false, Reason::kTimerLongest).screen, false);
    EXPECT_EQ(wakeOf(true, false, Reason::kAgain).active, false);
    // The touch controller's line fell. It may have started again by itself: nothing is lit before it has been asked for the event.
    EXPECT_EQ(wakeOf(true, false, Reason::kTouch).active, false);
    EXPECT_EQ(wakeOf(true, false, Reason::kTouch).screen, false);
    EXPECT_EQ(wakeOf(true, true, Reason::kTouch).active, true);   // asked for meanwhile, and it was a double tap
    EXPECT_EQ(wakeOf(true, true, Reason::kTouch).screen, true);
    EXPECT_EQ(wakeOf(true, false, Reason::kTimerTest).active, true);
    EXPECT_EQ(wakeOf(true, false, Reason::kTimerTest).screen, false);
    EXPECT_EQ(wakeOf(false, false, Reason::kNone).active, false);
    // an alarm is no person: the panel stays dark unless somebody asked for it as well
    EXPECT_EQ(wakeOf(true, false, Reason::kAlarm).screen, false);
    EXPECT_EQ(wakeOf(true, true, Reason::kAlarm).screen, true);
}

static void testHowLong() {
    EXPECT_EQ(secondsOf(0u, 7200u, false), 7200);
    EXPECT_EQ(secondsOf(0u, 0u, false), 0);            // no limit wanted, none made up
    EXPECT_EQ(secondsOf(60u, 7200u, false), 60);
    EXPECT_EQ(secondsOf(60u, 7200u, true), 60);        // a charger never makes it longer
    for (uint32_t planned : {0u, 1000u}) for (uint32_t longest : {0u, 7200u}) EXPECT_EQ(secondsOf(planned, longest, true), 5 * 60);
}

void testVotesOnlyWithEverythingAtRest() {
    EXPECT_EQ(votesMayGo(true, 3u, true, 0, false), true);
    EXPECT_EQ(votesMayGo(true, 3u, true, 0, true), false);     // the video core works, or somebody has switched it on since
    EXPECT_EQ(votesMayGo(false, 3u, true, 0, false), false);
    EXPECT_EQ(votesMayGo(true, 2u, true, 0, false), false);
    EXPECT_EQ(votesMayGo(true, 3u, false, 0, false), false);   // another core is still up
    EXPECT_EQ(votesMayGo(true, 3u, true, 1, false), false);    // the storage was not asked
    EXPECT_EQ(votesMayGo(true, 3u, true, -1, false), false);   // or did not come to rest
}

// PSCI's SET_SUSPEND_MODE as Gunyah's public source has it (psci_osi.c, psci_switch_suspend_mode): the mode that is on already is granted without a
// look; 0 (the firmware decides) is refused (-3, DENIED) unless every other core is off, 1 (the system) while another one is neither off nor awake.
struct Firmware {
    uint32_t mode = 0u, asked = 0u, coresUp = 0u, leaving = 0u;   // coresUp: awake; leaving: halfway, one is gone at each pause
    int32_t set(uint32_t to) {
        ++asked;
        if (to == mode) return 0;
        if (leaving != 0u || (to == 0u && coresUp != 0u)) return -3;
        mode = to;
        return 0;
    }
};
void deepSleep(Firmware &fw, SuspendMode &m) {
    m.begin();
    EXPECT_EQ(m.ours(), false);
    EXPECT_EQ(m.rc(), 1);
    m.enter([&](uint32_t to) { return fw.set(to); }, [&] { if (fw.leaving != 0u) --fw.leaving; });
}

void testEverySleepAsksForItsMode() {
    Firmware fw;
    SuspendMode m;
    fw.leaving = 3u;
    deepSleep(fw, m);
    EXPECT_EQ(m.ours(), true);
    EXPECT_EQ(fw.mode, 1);               // and nothing here gives it back
    // The second sleep starts with the mode on. A core that is still up must be noticed all the same: no votes, no deep state.
    fw.coresUp = 1u;
    fw.asked = 0u;
    deepSleep(fw, m);
    EXPECT_EQ(m.ours(), false);
    EXPECT_EQ(m.rc(), -3);
    EXPECT_EQ(fw.asked, 200);            // an end to the asking
    EXPECT_EQ(votesMayGo(m.ours(), 3u, true, 0, false), false);
    EXPECT_EQ(fw.mode, 1);
    fw.coresUp = 0u;
    fw.leaving = 2u;
    deepSleep(fw, m);
    EXPECT_EQ(m.ours(), true);
    EXPECT_EQ(fw.mode, 1);
    m.begin();                           // a sleep that is cut short does not ask
    EXPECT_EQ(m.ours(), false);
}

int main() {
    sleep_test::testCallbacks();
    sleep_test::testCoverRevalidation();
    sleep_test::testCleanupBlocksSuspend();
    sleep_test::testReadBlocksSuspend();
    testEverySleepAsksForItsMode();
    testVotesOnlyWithEverythingAtRest();
    testHowLong();
    testPlanIsLookedAtAgain();
    testChargingDoesNotEnd();
    testBlankingOnTheWay();
    testSomebodyWaits();
    testShallowSleepsGetRarer();
    testWhoWakesIt();
    if (gFail) { std::fprintf(stderr, "sleep_plan_host_test: %d failure(s)\n", gFail); return 1; }
    std::printf("sleep_plan_host_test: ALL PASSED (plan looked at again, somebody waits, shallow sleeps, who wakes it, how long)\n");
    return 0;
}
