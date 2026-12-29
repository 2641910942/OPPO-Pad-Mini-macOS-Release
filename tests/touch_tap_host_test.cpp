// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test of Opd2515TouchTap.h: the touch controller sleeps while the screen is dark, or a double tap lights it.
// Expected values: the command as the stock touch service sends it (A6 7F FF FF FF), the sleep command 0x84 and its frame, the event layout and checksums of OPPO's gt99x6_core.c (written
// out here a second time), two firmware versions and the make-up of a first picture as read from the tablet on 2026-12-25.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>

#include "../board/opd2515/package/Opd2515TouchTap.h"

using namespace opd2515_touch;

namespace {

// ---- What goes over the bus ----
void seal(uint8_t *d, uint32_t size) {   // the last two bytes: the sum of the others, low byte first
    uint32_t sum = 0;
    for (uint32_t i = 0; i < size - 2u; ++i) sum += d[i];
    d[size - 2u] = static_cast<uint8_t>(sum);
    d[size - 1u] = static_cast<uint8_t>(sum >> 8);
}
struct Event {
    uint8_t d[42] = {};
    explicit Event(uint8_t type) {
        d[0] = 0x20;
        d[4] = type;
        for (uint32_t i = 8u; i < 40u; ++i) d[i] = static_cast<uint8_t>(0xf0u + i);   // coordinates; large, so that the sum needs both bytes
        seal(d, 8u);
        seal(d + 8, 34u);
    }
};

void testCommand() {
    static const uint8_t kStock[5] = {0xa6, 0x7f, 0xff, 0xff, 0xff}, kSingleTap[5] = {0xa6, 0xff, 0xef, 0xff, 0xff};
    uint8_t c[5] = {};
    gestureCommand(kGestureDoubleTapBit, c);
    assert(memcmp(c, kStock, 5) == 0);
    gestureCommand(12u, c);
    assert(memcmp(c, kSingleTap, 5) == 0);
}

void testSleepCommand() {   // goodix_enter_sleep: length 4, command 0x84, then the sum of what follows the first two bytes, low byte first
    assert(sizeof(kSleepPacket) == 6u && kSleepPacket[0] == 0u && kSleepPacket[1] == 0u && kSleepPacket[2] == 4u && kSleepPacket[3] == 0x84u);
    const uint32_t sum = kSleepPacket[2] + kSleepPacket[3];
    assert(kSleepPacket[4] == (sum & 0xffu) && kSleepPacket[5] == sum >> 8);
}

void testFirmwareName() {
    static const uint8_t kNormal[28] = {0x42, 0x45, 0x52, 0x4c, 0x49, 0x4e, 0x01, 0x00, 0x05, 0x00, 0x39, 0x39, 0x36, 0x36, 0x00, 0x00,
                                        0x00, 0x00, 0x03, 0xc8, 0x06, 0x17, 0x00, 0xff, 0x00, 0x00, 0x87, 0x04};
    static const uint8_t kGest[28] = {0x42, 0x45, 0x52, 0x4c, 0x49, 0x4e, 0x01, 0x00, 0x05, 0x00, 0x47, 0x45, 0x53, 0x54, 0x00, 0x00,
                                      0x00, 0x00, 0x00, 0x01, 0x01, 0x04, 0x00, 0xff, 0x00, 0x00, 0xfa, 0x03};
    assert(!gestureFirmwareRuns(kNormal) && gestureFirmwareRuns(kGest));
}

void testEvents() {
    assert(tapOf(Event(0xcc).d) == Tap::kDouble);
    assert(tapOf(Event(0x4c).d) == Tap::kSingle);
    assert(tapMatchesWakeMode(Tap::kDouble, kTapWakeDouble) && !tapMatchesWakeMode(Tap::kSingle, kTapWakeDouble));
    assert(tapMatchesWakeMode(Tap::kSingle, kTapWakeSingle) && !tapMatchesWakeMode(Tap::kDouble, kTapWakeSingle));
    assert(!tapMatchesWakeMode(Tap::kDouble, kTapWakeOff) && !tapMatchesWakeMode(Tap::kSingle, kTapWakeOff));
    for (const uint8_t other : {0xdd, 0xaa, 0xbb, 0xab, 0xba, 0x00}) assert(tapOf(Event(other).d) == Tap::kOther);
    const uint8_t empty[42] = {};   // right after the command: nothing yet, although the sums of zeros are "good"
    const uint8_t reset[42] = {0x00, 0x01, 0x06, 0x01, 0x00, 0x00, 0x48, 0x00};   // after a reset
    assert(tapOf(empty) == Tap::kNothing && tapOf(reset) == Tap::kNothing);
    for (uint32_t i = 0; i < 42u * 8u; ++i) {   // one wrong bit anywhere is never a valid tap
        Event e(0xcc);
        e.d[i / 8u] = static_cast<uint8_t>(e.d[i / 8u] ^ (1u << (i % 8u)));
        assert(tapOf(e.d) == (i == 5u ? Tap::kNothing : Tap::kDamaged));
        Event s(0x4c);
        s.d[i / 8u] = static_cast<uint8_t>(s.d[i / 8u] ^ (1u << (i % 8u)));
        assert(tapOf(s.d) == (i == 5u ? Tap::kNothing : Tap::kDamaged));
    }
    uint8_t bus[42];
    memset(bus, 0xff, sizeof(bus));   // the bus without an answer
    assert(tapOf(bus) == Tap::kDamaged);
}

// Made like the recorded first picture (1499 of 1536 cells 0, 21 cells 0xffff, 16 something else). The untouched panel reads 9755 to 10100, a firm finger takes 255 away.
void testFirstPicture() {
    constexpr uint32_t kCells = 1536u;
    std::vector<uint8_t> p(kCells * 2u);
    const auto put = [&p](uint32_t i, uint32_t v) { p[2u * i] = static_cast<uint8_t>(v); p[2u * i + 1u] = static_cast<uint8_t>(v >> 8); };
    for (uint32_t i = 0; i < kCells; ++i) put(i, i % 73u == 0u ? 0xffffu : i % 97u == 0u ? 0x0100u : 0u);
    assert(pictureUnwritten(p.data(), kCells));
    for (uint32_t i = 0; i < kCells; ++i) put(i, 0xffffu);
    assert(pictureUnwritten(p.data(), kCells));
    for (uint32_t i = 0; i < kCells; ++i) put(i, 9755u + i % 346u - (i % 20u == 0u ? 255u : 0u));
    assert(!pictureUnwritten(p.data(), kCells));
    for (uint32_t i = 0; i < kCells; ++i) put(i, i % 2u ? 0x2700u : 0x26ffu);   // one byte of the two may well be 0 or 0xff
    assert(!pictureUnwritten(p.data(), kCells));
    for (uint32_t i = 0; i < 48u; ++i) put(i, 0u);   // a dead row is no reason to throw every picture away
    assert(!pictureUnwritten(p.data(), kCells));
}

// ---- The pen ----
void testPen() {
    PenSetup pen;
    // As OPDPenBridge passes them on when a pen connects: protocol, type, and the two forms of 0x6d.
    const uint8_t said[][3] = {{0x6a, 0x02, 0}, {0x69, 0x03, 0}, {0x6d, 0x41, 0x11}, {0x6d, 0x82, 0x22}, {0x6d, 0x81, 0x33}, {0x6e, 0x05, 0}};
    for (const auto &c : said) pen.keep(c, 3u);
    uint32_t kept = 0u;
    bool first = false, second = false, type = false;
    for (uint32_t i = 0; i < PenSetup::kSlots; ++i) {
        if (pen.len[i] == 0u) continue;
        ++kept;
        assert(pen.len[i] == 3u);
        if (pen.data[i][0] == 0x6d && pen.data[i][1] == 0x81 && pen.data[i][2] == 0x33) first = true;
        if (pen.data[i][0] == 0x6d && pen.data[i][1] == 0x82 && pen.data[i][2] == 0x22) second = true;
        if (pen.data[i][0] == 0x69 && pen.data[i][1] == 0x03) type = true;
    }
    assert(kept == 5u && first && second && type);
    // Nothing else is said again: the pen's switch itself, the gesture firmware, a reset, or too much.
    PenSetup none;
    uint8_t c[17] = {};
    for (uint32_t code = 0; code < 256u; ++code) {
        if (code >= 0x69u && code <= 0x6eu) continue;
        c[0] = static_cast<uint8_t>(code);
        none.keep(c, 2u);
    }
    c[0] = 0x69;
    none.keep(c, 17u);
    none.keep(c, 0u);
    for (uint32_t i = 0; i < PenSetup::kSlots; ++i) assert(none.len[i] == 0u);
    c[0] = 0x6d;
    c[1] = 0x02;   // left over from something else
    none.keep(c, 1u);
    c[0] = 0x69;
    none.keep(c, 16u);
    none.keep(c, 0u);
    assert(none.len[4] == 1u && none.len[0] == 16u);
    // After a reset it is told again, three times at most: each one without an answer holds up the fingers. The next reset counts anew.
    assert(!pen.due());
    pen.forgotten();
    assert(!pen.due());   // not switched on
    pen.on = true;
    for (int i = 0; i < 3; ++i) { assert(pen.due()); pen.tries++; }
    assert(!pen.due());
    pen.forgotten();
    assert(pen.due());
    pen.lost = false;     // answered
    assert(!pen.due());
}

// ---- A controller as the touch thread drives it ----
struct Chip {
    enum Does { kScans, kGestures, kDead, kSleeps } does = kScans;
    bool line = false, noLine = false, deaf = false, lies = false, refuses = false, taps = false, badRead = false;
    uint32_t resets = 0u, goodResets = 0u, failResets = 0u, lit = 0u, sleeps = 0u, asked = 0u;   // so many of the next resets are good, then so many go wrong

    void lineOff() { line = false; }
    bool reset() {
        assert(!line);
        ++resets;
        if (goodResets != 0u) --goodResets;
        else if (failResets != 0u) { --failResets; does = kDead; return false; }   // it was reset, but does not answer yet
        does = kScans;
        return true;
    }
    bool gestures() {
        assert(!line);   // while it still scans, its line would end a sleep
        if (refuses || does != kScans) return false;
        does = kGestures;
        line = !noLine;
        return line;
    }
    bool listen() {
        assert(line);
        if (badRead) { badRead = false; return false; }
        if (taps && does == kGestures) ++lit;
        taps = false;
        return does == kGestures;
    }
    bool wake() {
        for (uint32_t i = 0; i < 3u; ++i) if (reset()) return true;
        return false;
    }
    bool sleep() {
        assert(!line && does == kScans);   // the gesture firmware does not take it
        ++asked;
        if (deaf) return false;
        ++sleeps;
        does = kSleeps;
        return !lies;
    }
    bool rests(Rest as) const {
        return as == kRunning ? does == kScans && !line : as == kAsleep ? does == kSleeps && !line : as == kWaitsForTap && does == kGestures && line;
    }
};
struct Thread {
    Chip chip;
    TapWatch tap;
    bool on = true, rest = false;
    void dark(uint32_t looks = 1u) { while (looks-- != 0u) tap.dark(chip, on, rest); }
    void lit() { tap.lit(chip); }
};
constexpr uint32_t kNight = 5u * 3600u * 8u;   // five looks a second, eight hours

void testOff() {   // both switched off: nobody touches the controller, dark or lit
    Thread t;
    t.on = false;
    for (int i = 0; i < 3; ++i) { t.dark(100u); t.lit(); }
    assert(t.chip.resets == 0u && t.chip.rests(kRunning) && !t.tap.wasReset);
}

void testSleeps() {   // as delivered
    Thread t;
    t.on = false;
    t.rest = true;
    for (uint32_t night = 1u; night <= 3u; ++night) {
        t.dark();
        assert(t.tap.is == kAsleep && t.chip.rests(kAsleep));   // at the first look: the tablet may sleep itself right after
        t.dark(kNight);
        assert(t.chip.rests(kAsleep) && t.chip.asked == night && t.chip.resets == night - 1u);
        t.tap.wasReset = false;
        t.lit();
        assert(t.tap.is == kRunning && t.chip.rests(kRunning) && t.chip.resets == night && t.tap.wasReset);
        t.lit();
        assert(t.chip.resets == night);
    }
    t.chip.deaf = true;   // the command does not get out: it is reset and asked again now and then, not five times a second
    t.chip.asked = 0u;
    t.dark(kNight);
    assert(t.tap.is == kUnknown && t.chip.asked >= kNight / 50u && t.chip.asked <= kNight / 50u + 10u && t.chip.resets == 3u + t.chip.asked - 1u);
    t.chip.deaf = false;
    t.dark(50u);
    assert(t.tap.is == kAsleep && t.chip.rests(kAsleep));
}

void testSleepsAllTheSame() {   // the bus reports an error, but the command got out: a lit controller that sleeps would be a dead screen
    for (const uint32_t looks : {1u, 2u, 1000u}) {
        Thread t;
        t.on = false;
        t.rest = t.chip.lies = true;
        t.dark(looks);
        assert(t.chip.does == Chip::kSleeps && t.tap.is == kUnknown);
        t.lit();
        assert(t.tap.is == kRunning && t.chip.rests(kRunning) && t.tap.wasReset);
        t.dark();
        t.rest = false;   // switched off meanwhile
        t.dark();
        assert(t.tap.is == kRunning && t.chip.rests(kRunning));
    }
}

void testSleepsWithoutTheTap() {   // the tap comes first; a controller that refuses it, or has no line, sleeps
    Thread t;
    t.rest = true;
    t.dark(100u);
    assert(t.chip.rests(kWaitsForTap) && t.chip.asked == 0u);
    t.lit();
    t.chip.refuses = true;
    const uint32_t before = t.chip.resets;
    t.dark(kNight);
    assert(t.tap.refused && t.tap.is == kAsleep && t.chip.rests(kAsleep) && t.chip.asked == 1u && t.chip.resets == before + 2u);
    t.lit();
    assert(t.chip.rests(kRunning) && t.chip.resets == before + 3u);
}

void testNight() {
    Thread t;
    t.dark(kNight);
    assert(t.tap.is == kWaitsForTap && t.chip.rests(kWaitsForTap) && t.chip.resets == 1u && t.chip.lit == 0u);
    t.chip.taps = true;
    t.dark();
    assert(t.chip.lit == 1u);
    t.lit();
    assert(t.tap.is == kRunning && t.chip.rests(kRunning) && t.chip.resets == 2u && t.tap.wasReset);
    for (int i = 0; i < 1000; ++i) t.lit();
    assert(t.chip.resets == 2u);
}

void testRefused() {   // it scans as before this change, and is asked once for each time the screen goes dark
    Thread t;
    t.chip.refuses = true;
    for (uint32_t night = 1u; night <= 2u; ++night) {
        t.dark(kNight);
        assert(t.tap.is == kRunning && t.tap.refused && t.chip.rests(kRunning) && t.chip.resets == 2u * night);
        t.lit();
        assert(!t.tap.refused && t.chip.resets == 2u * night);
    }
    Thread n;   // no interrupt line, without platform sleep for example
    n.chip.noLine = true;
    n.dark(kNight);
    assert(n.tap.refused && n.chip.resets == 2u && n.chip.rests(kRunning));
}

void testSwitchedInTheDark() {
    Thread t;
    t.on = false;
    t.dark();
    t.on = true;
    t.dark();
    assert(t.chip.rests(kWaitsForTap));
    t.on = false;
    t.dark();
    assert(t.tap.is == kRunning && t.chip.rests(kRunning) && t.chip.resets == 2u);
    t.rest = true;
    t.dark();
    assert(t.chip.rests(kAsleep) && t.chip.resets == 2u);
    t.on = true;
    t.dark();
    assert(t.chip.rests(kWaitsForTap) && t.chip.resets == 3u);
    t.on = false;
    t.dark();
    assert(t.chip.rests(kAsleep) && t.chip.resets == 4u);
    t.rest = false;
    t.dark();
    assert(t.tap.is == kRunning && t.chip.rests(kRunning) && t.chip.resets == 5u);
}

void testStartsByItself() {   // a reset of its own, or a tap that cannot be read: it waits for a tap again at the same look
    Thread t;
    t.dark();
    t.chip.does = Chip::kScans;
    t.dark();
    assert(t.chip.rests(kWaitsForTap) && t.chip.resets == 2u);
    t.chip.badRead = true;
    t.dark();
    assert(t.chip.rests(kWaitsForTap) && t.chip.resets == 3u);
    t.lit();
    for (int night = 0; night < 2; ++night) {   // it does so all the time: not all night
        const uint32_t before = t.chip.resets;
        for (uint32_t i = 0; i < kNight; ++i) {
            if (t.tap.is == kWaitsForTap) t.chip.does = Chip::kScans;
            t.dark();
            if (i == 9u) assert(t.chip.rests(kWaitsForTap));
        }
        assert(t.tap.refused && t.chip.rests(kRunning) && t.chip.resets == before + 12u);
        t.lit();
    }
}

// The way into the gesture firmware fails, before it or behind it, and the screen comes on: the controller needs its reset then.
void testLitAfterwards() {
    for (const bool refuses : {false, true}) {
        Thread t;
        t.chip.refuses = refuses;
        t.chip.goodResets = refuses ? 1u : 0u;
        t.chip.failResets = refuses ? 3u : 1u;
        t.dark();
        assert(t.chip.does == Chip::kDead && t.tap.is == kUnknown);
        t.lit();
        assert(t.tap.is == kRunning && t.chip.rests(kRunning) && t.tap.wasReset);
    }
}

void testBroken() {   // it never answers again: tried now and then all night, but not five times a second
    Thread t;
    t.chip.failResets = 0xffffffffu;
    t.dark(kNight);
    assert(t.chip.resets >= kNight / 50u && t.chip.resets <= kNight / 50u + 10u);
    t.chip.failResets = 0u;
    t.dark(50u);
    assert(t.chip.rests(kWaitsForTap));
    t.chip.failResets = 0xffffffffu;
    const uint32_t before = t.chip.resets;
    for (uint32_t i = 0; i < 100u; ++i) t.lit();   // lit it is tried at every look: a tablet whose screen does not answer cannot be used
    assert(t.tap.is == kUnknown && t.chip.resets == before + 300u);
    t.chip.failResets = 0u;
    t.lit();
    assert(t.chip.rests(kRunning));
    // Once it has been well, or lit, a new failure is tried again at every look, not after ten seconds.
    for (const bool lit : {false, true}) {
        t.chip.failResets = 30u;
        t.dark(2000u);
        assert(t.chip.rests(kWaitsForTap));
        t.chip.failResets = lit ? 0xffffffffu : 5u;
        t.chip.does = Chip::kScans;
        t.dark(lit ? 40u : 1u);
        if (lit) t.lit();
        t.chip.failResets = lit ? 5u : t.chip.failResets;
        t.dark(6u);
        assert(t.chip.rests(kWaitsForTap));
    }
}

// Any number of failures anywhere, the screen on and off meanwhile, the setting changed: as soon as the controller answers again it does what the
// thread believes, and that is what is wanted.
void testFailures() {
    for (uint32_t k = 0; k < 2u * 2u * 2u * 2u * 2u * 10u * 4u; ++k) {
        const bool was = k & 1u, now = k & 2u, refuses = k & 4u, slept = k & 8u, sleeps = k & 16u;
        const uint32_t bad = k / 32u % 10u, lit = k / 320u;
        Thread t;
        t.rest = slept;
        t.on = was;
        t.chip.refuses = refuses;
        t.dark(3u);
        assert(t.chip.rests(t.tap.is));
        t.chip.failResets = bad;
        for (uint32_t i = 0; i < lit; ++i) {
            t.lit();
            assert(t.tap.is == kUnknown || (t.tap.is == kRunning && t.chip.rests(kRunning)));
        }
        t.on = now;
        t.rest = sleeps;
        t.dark(12u);
        t.chip.failResets = 0u;
        t.dark(50u);
        assert(t.tap.is == (now && !t.tap.refused ? kWaitsForTap : sleeps ? kAsleep : kRunning) && t.tap.refused == (refuses && (now || (was && lit == 0u))));
        assert(t.chip.rests(t.tap.is));
        t.lit();
        assert(t.tap.is == kRunning && t.chip.rests(kRunning));
    }
}

void testSingleTapAndHallCoverGuard() {
    assert(gestureBitForWakeMode(kTapWakeDouble) == kGestureDoubleTapBit);
    assert(gestureBitForWakeMode(kTapWakeSingle) == kGestureSingleTapBit);
    assert(effectiveTapWakeMode(kTapWakeDouble, false) == kTapWakeDouble);
    assert(effectiveTapWakeMode(kTapWakeSingle, false) == kTapWakeSingle);
    assert(effectiveTapWakeMode(kTapWakeDouble, true) == kTapWakeOff);
    assert(effectiveTapWakeMode(kTapWakeSingle, true) == kTapWakeOff);
    assert(effectiveTapWakeMode(99u, false) == kTapWakeOff);

    // Switching double-tap <-> single-tap while dark re-arms with the new gesture bit cleanly;
    // closing the magnetic cover disarms tap wake without leaving the line armed.
    Thread t;
    t.tap.darkMode(t.chip, effectiveTapWakeMode(kTapWakeDouble, false));
    assert(t.tap.is == kWaitsForTap && t.tap.armedMode == kTapWakeDouble && t.chip.resets == 1u);
    t.tap.darkMode(t.chip, effectiveTapWakeMode(kTapWakeSingle, false));
    assert(t.tap.is == kWaitsForTap && t.tap.armedMode == kTapWakeSingle && t.chip.resets == 2u);
    t.tap.darkMode(t.chip, effectiveTapWakeMode(kTapWakeSingle, true));
    assert(t.tap.is == kRunning && t.tap.armedMode == kTapWakeOff && t.chip.rests(kRunning));

    // Cover already closed before screen-off with sleep off: controller is never reset or armed.
    Thread closed;
    closed.tap.darkMode(closed.chip, effectiveTapWakeMode(kTapWakeSingle, true), false);
    assert(closed.tap.is == kRunning && closed.chip.resets == 0u && !closed.tap.wasReset);

    // Cover already closed before screen-off with sleep on: controller sleeps directly (0x84) with 0 resets.
    Thread closedSleep;
    closedSleep.tap.darkMode(closedSleep.chip, effectiveTapWakeMode(kTapWakeSingle, true), true);
    assert(closedSleep.tap.is == kAsleep && closedSleep.chip.resets == 0u && closedSleep.chip.sleeps == 1u);
}

} // namespace

int main() {
    testCommand();
    testSleepCommand();
    testFirmwareName();
    testEvents();
    testFirstPicture();
    testPen();
    testOff();
    testSleeps();
    testSleepsAllTheSame();
    testSleepsWithoutTheTap();
    testNight();
    testRefused();
    testSwitchedInTheDark();
    testStartsByItself();
    testLitAfterwards();
    testBroken();
    testFailures();
    testSingleTapAndHallCoverGuard();
    printf("touch_tap_host_test: ALL PASSED (commands, events, first picture, pen, nights asleep or waiting for a tap, resets that fail, single-tap & hall guard)\n");
    return 0;
}
