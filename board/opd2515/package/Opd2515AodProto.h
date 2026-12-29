// SPDX-License-Identifier: BSD-2-Clause-Patent
// Always-on display: what the panel is told, when a picture may be shown, and the order on the link to the panel. No kernel in here
// (Opd2515DpuProbe.cpp, Opd2515Aod.cpp, tests/aod_host_test.cpp).
//
// The panel (BOE XN254, command mode) refreshes itself from its own memory. For a still picture it needs one frame; after that the lanes rest.
// The commands are the ones of the device tree: qcom,mdss-dsi-lp1-command, -aod-low-mode-command, -aod-high-mode-command and -nolp-command.
// Nothing else is sent.
#ifndef OPD2515_AOD_PROTO_H
#define OPD2515_AOD_PROTO_H
#include <stdint.h>
#include "Opd2515DisplayProto.h"

namespace opd2515_aod {

// ---- 1. The panel's commands ----
enum Level : uint32_t { kNoLevel = 0u, kDim = 1u, kBright = 2u };
constexpr uint32_t kDbvDim = 0x0003u, kDbvBright = 0x0dbbu;   // the stock system calls them 10 nit and 50 nit

struct Batch {
    opd2515_disp::DsiDmaPkt pkt[4];
    uint32_t count;
    bool bad;
    void add(uint8_t type, const uint8_t *bytes, uint8_t n) {
        if (count >= 4u || !opd2515_disp::encodeDsiDmaPacket(type, bytes, n, &pkt[count])) { bad = true; return; }
        ++count;
    }
    void pageZero() {
        const uint8_t page[6] = {0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, 0x00u};
        add(0x39u, page, 6u);
    }
};
// lp1, and at once the wanted level: no moment at 50 nit on the way to 10. The level of this mode has its own place, four bytes into register 0x51.
inline Batch enterBatch(Level level) {
    const uint32_t v = level == kBright ? kDbvBright : kDbvDim;
    const uint8_t idle[1] = {0x39u}, at[2] = {0x6fu, 0x04u}, set[3] = {0x51u, static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v & 0xffu)};
    Batch b = {};
    b.pageZero();
    b.add(0x05u, idle, 1u);
    b.add(0x15u, at, 2u);
    b.add(0x39u, set, 3u);
    return b;
}
inline Batch leaveBatch(void) {   // nolp: the normal mode, dark until the normal brightness is written
    const uint8_t normal[1] = {0x38u}, dark[3] = {0x51u, 0x00u, 0x00u};
    Batch b = {};
    b.pageZero();
    b.add(0x05u, normal, 1u);
    b.add(0x39u, dark, 3u);
    return b;
}
// The way out has to arrive: the usual way to switch the panel on (0x11, 0x29) does not end the low power mode, the panel would stay dim and with few
// colours until the next clock. What did not arrive after some tries is owed, and whoever switches the panel on next sends it first.
struct Leave {
    static constexpr uint32_t kTries = 3u;
    bool owed;
    template <class Send> bool now(Send send) {
        owed = true;
        for (uint32_t i = 0u; i < kTries && owed; ++i) owed = !send();
        return !owed;
    }
    template <class Send> bool late(Send send) { return !owed || now(send); }
};

// Is the panel dark? `arrived`: bit 1 = 0x28 (display off), bit 2 = 0x10 (sleep); one of them is enough. Lanes that did not wake carry nothing,
// whatever the sender says.
constexpr bool isDark(bool lanesAwake, uint32_t arrived) { return lanesAwake && (arrived & 6u) != 0u; }

// ---- 2. When a picture is shown ----
enum Setting : uint32_t { kOff = 0u, kAlwaysDim = 1u, kAlwaysBright = 2u, kByLight = 3u, kSettings = 4u };

// The stock system's light rule (sensor file lux_aod.json: thrd-low 12, thrd-high 50): between them the level stays as it was. Without a
// reading, or when there was no level before: the dim one, which wears the panel less.
constexpr int32_t kLuxDim = 12, kLuxBright = 50;
constexpr Level levelOf(uint32_t setting, int32_t lux, Level was) {
    if (setting == kOff || setting >= kSettings) return kNoLevel;
    if (setting != kByLight) return setting == kAlwaysBright ? kBright : kDim;
    if (lux >= kLuxBright) return kBright;
    return lux > kLuxDim && was == kBright ? kBright : kDim;
}

enum class Why : uint32_t { kShown, kSetOff, kCovered, kBatteryLow, kOtherScreen, kNoSheet, kHours, kSleeps, kNoMemory, kPanelRefused };
constexpr const char *kWhy[10] = {"shown", "off", "cover closed", "battery below 10 %", "external display", "no digits from opd-tuned yet", "not at this hour", "the tablet sleeps",
                                  "no memory", "panel refused"};
struct Facts {
    uint32_t setting;
    bool covered, power, otherScreen;
    bool sheet;        // digits, date lines and the time zone are there: a clock that is wrong is worse than none
    int32_t percent;   // of the battery, below 0 = not known
    bool rests;        // outside the hours of screen.aodfrom and screen.aodto
};
// The clock is shown from `from` to `to`, minutes since midnight, also over midnight; the same twice = all day.
constexpr int32_t kDayMin = 1440;
struct Hours {
    int32_t from, to;
    constexpr bool allDay() const { return from == to || from < 0 || to < 0 || from >= kDayMin || to >= kDayMin; }
    constexpr bool shows(int32_t minute) const { return allDay() || (from < to ? minute >= from && minute < to : minute >= from || minute < to); }
};
// Battery: the stock system shows nothing below 10 % without power. Cover: our own rule, nobody sees the picture then.
constexpr int32_t kLowPercent = 10;
constexpr Why whyNot(const Facts &f) {
    if (f.setting == kOff || f.setting >= kSettings) return Why::kSetOff;
    if (f.covered) return Why::kCovered;
    if (f.percent >= 0 && f.percent < kLowPercent && !f.power) return Why::kBatteryLow;
    if (f.otherScreen) return Why::kOtherScreen;
    if (!f.sheet) return Why::kNoSheet;
    return f.rests ? Why::kHours : Why::kShown;
}

// ---- 3. The minutes of a sleep ----
// The boot core is alone then and counts by itself: the time when the sleep began, and the 19.2 MHz counter, which goes on.
constexpr uint64_t kTicksPerMs = 19200u, kNever = ~0ULL;
constexpr int64_t kMinuteMs = 60000, kEarlyMs = 300;   // the core looks at the key every ten seconds: a look just before the minute does both
struct Minutes {
    int64_t utcMs;    // the time at `ticks`
    uint64_t ticks;
    uint64_t next;    // when the next minute begins, kNever = no clock in this sleep

    int64_t at(uint64_t now) const { return utcMs + static_cast<int64_t>((now - ticks) / kTicksPerMs); }
    void follow(uint64_t now) { next = now + static_cast<uint64_t>(kMinuteMs - at(now) % kMinuteMs) * kTicksPerMs; }
    void begin(int64_t utc, uint64_t now) {
        utcMs = utc;
        ticks = now;
        follow(now);
    }
    bool due(uint64_t now) const { return next != kNever && now + static_cast<uint64_t>(kEarlyMs) * kTicksPerMs >= next; }
    // The minute to draw now, in UTC seconds, and on to the one after it.
    int64_t take(uint64_t now) {
        const uint64_t then = now + static_cast<uint64_t>(kEarlyMs) * kTicksPerMs;
        follow(then);
        return (at(then) - at(then) % kMinuteMs) / 1000;
    }
};

// Asked by the boot core before every wait. shown: our picture is on the panel; wanted: somebody waits for the screen, the sleep ends anyway; drawn:
// this sleep has been prepared for it; usable: the display can be brought up. A clock that would stand still ends the sleep instead, so that the panel
// can be switched off.
enum class Night : uint32_t { kNothing, kDraw, kEnd };
constexpr Night nightOf(bool shown, bool wanted, bool drawn, bool usable) {
    if (!shown || wanted) return Night::kNothing;
    return drawn && usable ? Night::kDraw : Night::kEnd;
}
constexpr uint32_t kEndsMost = 3u;   // so often in a row: a panel that cannot be switched off must not keep the tablet awake for good

// ---- 4. The link ----
// Offsets in the display's register window at 0x09800000. Io has rd(off), wr(off, v), us(n) (short, exact), nap() (a poll's pause) and
// now() (microseconds).
constexpr uint32_t kDsi = 0x2c0000u, kPhy = 0x2c1000u;   // kPhy = opd2515_disp::kDsiPhy0Phys - 0x09800000
constexpr uint32_t kDsiStatus = kDsi + 0x008u, kDsiSending = 1u << 2;
constexpr uint32_t kCtlFlush = 0x20018u, kPipes = 3u;
constexpr uint32_t kPipe[2] = {0x2d000u, 0x36000u}, kPipeAddress = 0x4cu, kPipeStride = 0x5cu;
constexpr uint32_t kFrames = 0x18f0acu;
constexpr uint32_t kRepeat = opd2515_disp::kIntf1TearAutoref, kRepeatOn = 0x80000000u, kEveryRefresh = kRepeatOn | 1u;
constexpr uint32_t kLanes = opd2515_disp::kDsiLanesAll5;

struct Picture { uint32_t address, stride; };
// In the low power mode the panel refreshes 30 times a second: three frames take 100 ms.
constexpr uint32_t kFrameLimitUs = 200000u, kIdleLimitUs = 25000u;

template <class Io> void point(Io &io, const Picture &p) {   // taken over with the next frame
    for (uint32_t i = 0u; i < 2u; ++i) {
        io.wr(kPipe[i] + kPipeAddress, p.address);
        io.wr(kPipe[i] + kPipeStride, p.stride);
    }
    io.wr(kCtlFlush, kPipes);
}

// Waits until the frame that carries what was flushed is over: the flush bits fall when it begins, and the second count after that is the
// beginning of the frame after the next at the latest.
template <class Io> bool arrived(Io &io, uint32_t limitUs) {
    const uint64_t t0 = io.now();
    while ((io.rd(kCtlFlush) & kPipes) != 0u) {
        if (io.now() - t0 >= limitUs) return false;
        io.nap();
    }
    const uint32_t from = io.rd(kFrames);
    while (io.rd(kFrames) - from < 2u) {
        if (io.now() - t0 >= limitUs) return false;
        io.nap();
    }
    return true;
}

template <class Io> bool quiet(Io &io) {   // no frame on its way, every lane idle
    const uint64_t t0 = io.now();
    for (;;) {
        if ((io.rd(kDsiStatus) & kDsiSending) == 0u && opd2515_disp::dsiPhyLanesIdle(io.rd(kPhy + opd2515_disp::kDsiPhyIdleStatOff), kLanes)) return true;
        if (io.now() - t0 >= kIdleLimitUs) return false;
        io.nap();
    }
}

// One picture into the panel's memory, then silence. The link must be awake.
template <class Io> bool sendPicture(Io &io, const Picture &p, uint32_t limitUs) {
    point(io, p);
    io.wr(kRepeat, kEveryRefresh);
    const bool there = arrived(io, limitUs);
    io.wr(kRepeat, 0u);   // whatever happened: nothing may follow into resting lanes
    io.us(1000u);         // a frame that has just begun: its first lines are still on their way to the link, which looks idle until then
    return quiet(io) && there;
}

// dsi_phy_hw_v7_2: ulps_request and ulps_exit, as dsi0EnterUlpsLocked and dsi0ExitUlpsLocked do it. The mask of the lanes that rest after it.
template <class Io> uint32_t lanesRest(Io &io) {
    io.wr(kPhy + opd2515_disp::kDsiPhyUlpsReqOff, kLanes);
    io.us(150u);
    io.wr(kPhy + opd2515_disp::kDsiPhyClkLnCfgOff, 0u);
    io.us(50u);
    return opd2515_disp::dsiPhyLanesInUlps(io.rd(kPhy + opd2515_disp::kDsiPhyUlpsStatOff));
}
template <class Io> uint32_t lanesWake(Io &io, uint32_t clockLane) {
    io.wr(kPhy + opd2515_disp::kDsiPhyClkLnCfgOff, clockLane);
    io.wr(kPhy + opd2515_disp::kDsiPhyUlpsExitOff, kLanes);
    io.us(1100u);
    io.wr(kPhy + opd2515_disp::kDsiPhyUlpsReqOff, 0u);
    io.wr(kPhy + opd2515_disp::kDsiPhyUlpsExitOff, 0u);
    io.wr(kPhy + opd2515_disp::kDsiPhyUlpsClrOff, kLanes);
    io.wr(kPhy + opd2515_disp::kDsiPhyUlpsClrOff, 0u);
    io.us(150u);
    return opd2515_disp::dsiPhyLanesInUlps(io.rd(kPhy + opd2515_disp::kDsiPhyUlpsStatOff));
}

// What the lanes do after a picture in the middle of a sleep. rebuilt: the wake writes the display's stored registers back, and in those they rest,
// whatever happened to this picture.
constexpr uint32_t restAfter(bool rebuilt, uint32_t rest) { return rebuilt ? kLanes : rest; }

struct Renewed {
    bool sent;       // the panel has the new picture
    uint32_t rest;   // lanes that rest again, kLanes = all
};
// A new picture while the panel stays in its low power mode. macOS's picture is what the pipes point at when this is over: the wake shows it with
// its first frame, as after a dark screen.
template <class Io> Renewed renew(Io &io, const Picture &ours, const Picture &theirs, uint32_t clockLane, uint32_t limitUs) {
    Renewed r = {false, 0u};
    const bool awake = lanesWake(io, clockLane) == 0u || lanesWake(io, clockLane) == 0u;
    if (awake) r.sent = sendPicture(io, ours, limitUs);
    r.rest = quiet(io) || !awake ? lanesRest(io) : 0u;   // never the request into a frame
    point(io, theirs);
    return r;
}

}  // namespace opd2515_aod
#endif
