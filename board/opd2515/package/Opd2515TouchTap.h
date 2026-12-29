// SPDX-License-Identifier: BSD-2-Clause-Patent
// The touch controller (GT9966) while the screen is dark: it sleeps, or a double tap lights the screen. What it is told, what it answers, and when it
// needs a reset. Nothing of the kernel in here (Opd2515TouchProbe.cpp, tests/touch_tap_host_test.cpp).
//
// The controller has a second firmware for the dark screen. Command 0xA6 starts it; the 32-bit mask behind it names what must NOT be reported, low
// byte first. It then scans by itself, pulls its interrupt line (GPIO 55) low when it has seen a gesture, and leaves 42 bytes. Only a reset ends it.
// Read in OPPO's public driver (gt99x6_core.c: gt_chip_get_irq_reason, gt_chip_get_gesture); the numbers of the mask's bits are those of the stock
// touch service. Seen on the tablet: after the command the firmware's name is "GEST", after a reset "9966" again.
//
// Command 0x84 puts it to sleep (goodix_brl_core.c of OPPO's public oplus_touchscreen_v2 driver: goodix_enter_sleep, sent when the panel goes off). It has
// no answer, and again only a reset ends it.
#pragma once
#include "Opd2515TouchProto.h"

namespace opd2515_touch {

constexpr uint32_t kGestureLen = 42u, kGestureHeadLen = 8u;
constexpr uint32_t kGestureDoubleTapBit = 7u, kGestureSingleTapBit = 12u;
constexpr uint8_t  kGestureCmd = 0xa6u, kGestureThere = 0x20u, kGestureDoubleTap = 0xccu, kGestureSingleTap = 0x4cu;
constexpr uint32_t kFwVersionLen = 28u, kFwPatchAt = 10u;

enum TapWakeMode : uint32_t { kTapWakeOff = 0u, kTapWakeDouble = 1u, kTapWakeSingle = 2u };

inline uint32_t gestureBitForWakeMode(uint32_t mode) {
    return mode == kTapWakeSingle ? kGestureSingleTapBit : kGestureDoubleTapBit;
}

inline uint32_t effectiveTapWakeMode(uint32_t configuredMode, bool coverClosed) {
    if (coverClosed) return kTapWakeOff;
    return (configuredMode == kTapWakeDouble || configuredMode == kTapWakeSingle) ? configuredMode : kTapWakeOff;
}

// As it goes to the command address: state, answer, length, command, the sum of the last two in two bytes.
constexpr uint8_t kSleepPacket[6] = {0x00u, 0x00u, 0x04u, 0x84u, 0x88u, 0x00u};

inline void gestureCommand(uint32_t bit, uint8_t out[5]) {
    const uint32_t mask = ~(1u << bit);
    out[0] = kGestureCmd;
    for (uint32_t i = 0u; i < 4u; ++i) out[1u + i] = static_cast<uint8_t>(mask >> (8u * i));
}
// version: kFwVersionLen bytes at 0x10014
inline bool gestureFirmwareRuns(const uint8_t *version) { return memcmp(version + kFwPatchAt, "GEST", 4u) == 0; }

enum class Tap : uint32_t { kNothing, kDamaged, kOther, kDouble, kSingle };
inline Tap tapOf(const uint8_t d[kGestureLen]) {
    if ((d[0] & kGestureThere) == 0u) return Tap::kNothing;
    if (!goodixChecksum16LeValid(d, kGestureHeadLen) || !goodixChecksum16LeValid(d + kGestureHeadLen, kGestureLen - kGestureHeadLen)) return Tap::kDamaged;
    if (d[4] == kGestureDoubleTap) return Tap::kDouble;
    if (d[4] == kGestureSingleTap) return Tap::kSingle;
    return Tap::kOther;
}
inline bool tapMatchesWakeMode(Tap tap, uint32_t mode) {
    return (mode == kTapWakeDouble && tap == Tap::kDouble) ||
           (mode == kTapWakeSingle && tap == Tap::kSingle);
}

// The first picture after a reset is memory that nobody has written: nearly all 0, some 0xffff. It looks like a finger. A cell of the living panel
// reads about 10000.
inline bool pictureUnwritten(const uint8_t *cells, uint32_t n) {
    uint32_t none = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t v = cells[2u * i] | static_cast<uint32_t>(cells[2u * i + 1u]) << 8u;
        none += v == 0u || v == 0xffffu ? 1u : 0u;
    }
    return none > n / 8u;
}

// What the pen has set up in the controller over Bluetooth (commands 0x69 to 0x6e; 0x6d has two forms, told apart by the low bits of its first byte).
// The pen says it once, when it connects, and a reset forgets it: so the last one of each is kept and said again.
struct PenSetup {
    static constexpr uint32_t kSlots = 7u, kMax = 16u;
    uint8_t len[kSlots] = {}, data[kSlots][kMax] = {};
    bool on = false;      // the controller has been told to look for the pen
    bool lost = false;    // a reset of ours since
    uint32_t tries = 0u;  // to say it again; one without an answer takes a tenth of a second, and nothing is read meanwhile
    void forgotten() { lost = true; tries = 0u; }
    bool due() const { return on && lost && tries < 3u; }
    void keep(const uint8_t *cmd, uint32_t n) {
        if (n == 0u || n > kMax || cmd[0] < 0x69u || cmd[0] > 0x6eu) return;
        const uint32_t slot = cmd[0] == 0x6du && n > 1u && (cmd[1] & 3u) == 2u ? kSlots - 1u : cmd[0] - 0x69u;
        len[slot] = static_cast<uint8_t>(n);
        memcpy(data[slot], cmd, n);
    }
};

// How the controller spends the time. kUnknown: something has failed on the way, nobody knows what it does now; the next look tries again.
enum Rest : uint32_t { kRunning, kWaitsForTap, kUnknown, kAsleep };

// The touch thread's part. It looks about five times a second while the screen is dark, and at once when the line falls. The chip's methods:
//   reset()     false = it does not answer             gestures()  start the second firmware, then listen to the line; false = neither
//   lineOff()   nobody listens any more                listen()    has the line fallen? take what is there; false = start over
//   wake()      a reset with several tries, true = it scans as usual      sleep()    only for one that scans; false = the bus reports an error
struct TapWatch {
    static constexpr uint32_t kAtOnce = 10u, kThen = 50u;
    Rest is = kRunning;
    uint32_t armedMode = kTapWakeOff; // kTapWakeDouble or kTapWakeSingle while is == kWaitsForTap
    bool refused = false;    // since the screen went dark: not asked again, or it would be reset five times a second all night
    bool wasReset = false;   // by us, and no good picture since
    uint32_t looks = 0u, lost = 0u;

    // tapOn/mode: double or single tap wake comes first. sleepOn: otherwise it sleeps, also after cover close or gesture refusal.
    template <class Chip> void dark(Chip &chip, bool tapOn, bool sleepOn = false) {
        darkMode(chip, tapOn ? kTapWakeDouble : kTapWakeOff, sleepOn);
    }
    template <class Chip> void darkMode(Chip &chip, uint32_t mode, bool sleepOn = false) {
        if (is == kWaitsForTap && !chip.listen()) {
            is = kUnknown;
            armedMode = kTapWakeOff;
            if (++lost > kAtOnce) refused = true;   // it does not stay with it
        }
        const uint32_t wantMode = (!refused && (mode == kTapWakeDouble || mode == kTapWakeSingle)) ? mode : kTapWakeOff;
        const Rest want = wantMode != kTapWakeOff ? kWaitsForTap : sleepOn ? kAsleep : kRunning;
        if (is == want && (want != kWaitsForTap || armedMode == wantMode)) { looks = 0u; return; }
        // One that never answers must not keep the tablet busy: at every look for ten looks, then every ten seconds.
        if (++looks > kAtOnce && looks % kThen != 0u) return;
        go(chip, want, wantMode);
    }
    template <class Chip> void lit(Chip &chip) {
        refused = false;
        looks = lost = 0u;
        if (is != kRunning) go(chip, kRunning, kTapWakeOff);
    }

private:
    template <class Chip> void go(Chip &chip, Rest want, uint32_t wantMode) {
        chip.lineOff();   // a controller that scans pulls it too, and that would end a sleep
        wasReset = true;
        armedMode = kTapWakeOff;
        if (want == kWaitsForTap) {
            if (!chip.reset()) { is = kUnknown; return; }
            if (chip.gestures()) { is = kWaitsForTap; armedMode = wantMode; return; }
            refused = true;
        }
        const bool scans = (want == kAsleep && is == kRunning) || chip.wake();
        // A command that failed on the bus may have got out all the same: nobody knows then, and only a reset helps.
        is = !scans ? kUnknown : want != kAsleep ? kRunning : chip.sleep() ? kAsleep : kUnknown;
    }
};

}  // namespace opd2515_touch
