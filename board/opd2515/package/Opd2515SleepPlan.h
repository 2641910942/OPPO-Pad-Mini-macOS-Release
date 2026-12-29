// SPDX-License-Identifier: BSD-2-Clause-Patent
// Decisions around a platform sleep that depend on nothing but what the parts say (Opd2515Sleep.cpp, tests/sleep_plan_host_test.cpp).
//
// goDown() makes the plan for a deep sleep while the system still runs. Until the cores go off, seconds pass (the disk's cache alone may take
// 20 s): somebody presses the power key, an external screen ends late, a part refuses. So the last core looks once more, and only a plan that
// still holds is carried out. A display that is lit must keep its rail (mmcx.lvl) and the memory's bandwidth (MC0, SH0, MM0): without them the
// tablet restarts, or the first access to the display after the wake never ends.
// The same goes for a video core that is still on: its rails, its bus and the memory.
#ifndef OPD2515_SLEEP_PLAN_H
#define OPD2515_SLEEP_PLAN_H
#include <stdint.h>

namespace opd2515_sleep {

enum Cut : uint32_t {
    kAsPlanned = 0u,
    kSomebodyWaits = 1u,    // no votes, awake at once
    kDisplayRestless = 2u,  // no votes, awake after limitMs()
    kPartRefused = 3u,      // the votes did not go out: a shallow sleep, awake after limitMs()
};
constexpr uint32_t kPanelRests = 1u, kDisplayOff = 2u;   // opd2515_dpu_rest_state()
constexpr int kDisplayStored = 0;                        // opd2515_dpu_power_save(): the plan has a vote for the display's rail

// down: goDown() has run and comeUp() has not. wanted: the screen was asked for since. charging: a fast charging session did not end, so its
// thread has to run again soon.
constexpr Cut cutOf(bool down, bool wanted, uint32_t display, int stored, bool charging) {
    if (wanted) return kSomebodyWaits;
    if (!down || (display & kPanelRests) == 0u) return kDisplayRestless;
    if (stored == kDisplayStored && (display & kDisplayOff) == 0u) return kDisplayRestless;
    return charging ? kPartRefused : kAsPlanned;
}

// Whether the votes that take the rails and the memory's bandwidth away may be written: only for the deepest state, with every other core off (osi, rest),
// the storage controller at rest, and the video core off. Asked by the last core, so nothing can change after the answer.
constexpr bool votesMayGo(bool osi, uint32_t depth, bool rest, int storage, bool videoOn) { return osi && depth == 3u && rest && storage == 0 && !videoOn; }

// Who decides about the states of a cluster and of the chip (PSCI's suspend mode): the firmware (0, as after a start) or the system (1). The deep
// states of a sleep need the system. It stays so after the sleep, as Linux leaves it: given back to the firmware, 15 to 34 % of the large cores'
// timer wakes out of C4 came more than 0.34 ms late from the first sleep on (before it: none, and 0.04 ms on average), and Apple's software decoder
// was 13 % slower (tablet, 2026-12-28).
// The firmware looks at the other cores before it changes the mode: 0 wants all of them off, 1 refuses while one is halfway. The mode that is on
// already is granted without a look (public sources of Gunyah, psci_osi.c, and of Trusted Firmware). A sleep relies on that look, so each one starts
// from 0, and asks a few times while the others are on their way out.
class SuspendMode {
public:
    void begin() { ours_ = false; rc_ = 1; }   // a sleep that never asks (cut short, not deep) has nothing from the one before
    // ask: SET_SUSPEND_MODE, 0 = done.
    template <typename Ask, typename Pause> void enter(Ask ask, Pause pause) {
        for (uint32_t i = 0; i < 200u; ++i) {
            rc_ = ask(0u);
            if (rc_ == 0) rc_ = ask(1u);
            if (rc_ == 0) break;
            pause();
        }
        ours_ = rc_ == 0;
    }
    bool ours() const { return ours_; }   // this sleep may ask for the states of a cluster and of the chip
    int32_t rc() const { return rc_; }    // the firmware's last answer, 1 = not asked
private:
    bool ours_ = false;
    int32_t rc_ = 1;
};

// A sleep that saves little ends by itself and is tried again; one that is refused every time soon costs no more than the wakes: 1, 2, 4 .. 64 min.
constexpr uint32_t limitMs(uint32_t row) { return 60000u << (row < 6u ? row : 6u); }
constexpr bool again(uint32_t cut, uint32_t row, uint32_t asleepMs) { return cut >= kDisplayRestless && asleepMs >= limitMs(row); }

// After how many seconds a sleep ends by itself. planned: set for this sleep already, 0 = no; longest: the user's longest, 0 = none. Nobody watches
// the battery meanwhile, so with a charger it is five minutes at most.
constexpr uint32_t kChargerS = 300u;
constexpr uint32_t secondsOf(uint32_t planned, uint32_t longest, bool charger) {
    const uint32_t s = planned != 0u ? planned : longest;
    return charger && (s == 0u || s > kChargerS) ? kChargerS : s;
}

// macOS blanks a lit screen for two reasons. After its display timeout the driver keeps the picture and wakes the display again (`fb autowake`), and
// every 45 s it tells macOS that somebody is there (`kbd keepalive`), so that the timeout never comes. On the way to a sleep either of them would
// end the sleep, so both are held back from the announcement on. sinceMs: how long ago that was, ~0 = there was none. An announced sleep that has
// neither come nor been called off after a minute does not count any more.
constexpr uint32_t kOnItsWayMs = 60000u;
constexpr bool onItsWay(uint64_t sinceMs) { return sinceMs < kOnItsWayMs; }
constexpr bool wakesBlankScreen(bool wanted, bool screenOff, uint64_t sinceMs) { return wanted && !screenOff && !onItsWay(sinceMs); }

// kTouch: the touch controller's line fell. Whether that was a double tap is known when the touch thread has asked it; that lights the screen then.
enum class Reason : uint32_t { kNone, kKey, kTimerTest, kTimerLongest, kAgain, kAlarm, kTouch };
struct Wake {
    bool active;   // ask macOS for a full wake; otherwise the screen stays dark and the system goes back to sleep by itself
    bool screen;   // switch the panel on
};
constexpr Wake wakeOf(bool slept, bool wanted, Reason r) {
    const bool nobody = !slept || r == Reason::kTimerLongest || r == Reason::kAgain || r == Reason::kTouch;
    return {wanted || !nobody, wanted || (slept && r == Reason::kKey)};
}
constexpr uint32_t nextRow(uint32_t row, uint32_t cut, Reason r) { return r == Reason::kAgain && cut >= kDisplayRestless ? row + 1u : 0u; }

}  // namespace opd2515_sleep
#endif
