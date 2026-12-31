// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test of Opd2515TouchTap.h: the touch controller sleeps while the screen is dark, or a double tap lights it.
// Expected values: the command as the stock touch service sends it (A6 7F FF FF FF), the sleep command 0x84 and its frame, the event layout and checksums of OPPO's gt99x6_core.c (written
// out here a second time), two firmware versions and the make-up of a first picture as read from the tablet on 2026-12-25.
#undef NDEBUG
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <vector>

#include "../board/opd2515/package/Opd2515TouchTap.h"

using namespace opd2515_touch;
static_assert(sizeof(TapWatch) == 20, "wake tracking fits in the existing padding");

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

// Exercise the driver's TapChip and SPI buffers with a GT9966 that holds
// GPIO55 until its event and its differential frame have both been taken.
constexpr uint32_t kGoodixGesAddrD = 0x10274;
constexpr uint8_t kGoodixSpiReadFlag = 0xf1, kGoodixSpiWriteFlag = 0xf0;
struct GoodixFwVersion { uint8_t prefix[10], patch_pid[8], rest[10]; };
struct GoodixSession {
    static constexpr uint32_t kFrameMaxReadLen = 4096;
    uint32_t matchedFwAddr = 0x10014, cmdAddr = 0x10174, frameDataAddr = 0x1036c, dummyLen = 3;
    GoodixFwVersion refFw = {};
    TapWatch tap;
    PenSetup pen;
    uint8_t frameTx[kFrameMaxReadLen + 16] = {}, frameRx[kFrameMaxReadLen + 16] = {};
    struct Spi { uint32_t snap_dma_tx, snap_dma_rx, snap_irq; } spi = {};
    struct Pin { uint32_t rd32(unsigned off); } tlmmIrq;
};
enum class Race { None, DuringRead, DuringClear, DuringFirmware, ResetDuringRead, ResetDuringClear, NewFrame, NewFrameTap, BadHeaderTap,
                  Stuck, Slow, ReadError, ClearError, LostAck, GestureAckError, ResumeDuringAck };
struct Controller {
    uint8_t event[42] = {}, frame[4096] = {};
    unsigned ms = 0, releaseAt = 0, arms = 0, wakes = 0, ends = 0;
    unsigned fullReads = 0, clears = 0, eventReads = 0, eventClears = 0, fwReads = 0;
    char log[160] = {};
    bool reset = false, badLevel = false, failVersion = false;
    unsigned transfers = 0, expireAt = 0, cancelAt = 0, diagnosticReads = 0;
    unsigned hbpMs = 0, resets = 0, commands = 0;
    unsigned corruptTap = 0, sleeps = 0;
    unsigned disarms = 0, failedEventReads = 0, failEventAt = 0, gestureAcks = 0;
    bool resumePending = false, resumeAtDisarm = false;
    bool reading = false, rechecking = false;
    unsigned finished = 0, recheckReads = 0;
    bool failDisarm = false, failArmRollback = false;
    uint8_t tapCode = 0xcc;
    bool closed = false, closeDuringRead = false;
    Race race = Race::None;
    bool low() const {
        if (race == Race::GestureAckError || race == Race::ResumeDuringAck) return false;
        // A frame ACK can release the pin before the overlapping event
        // has been fetched. The post-ACK event read must still happen.
        if (race == Race::DuringClear && clears) return false;
        return ms < releaseAt || event[0] || frame[0];
    }
    void tap() { memcpy(event, Event(tapCode).d, sizeof(event)); }
    void watchdogReset() {
        event[0] = 0x40;
        event[2] = 6;
        event[3] = 8;
    }
    void uplink(unsigned len = 3092u) {
        frame[0] = 0x80;
        frame[6] = static_cast<uint8_t>(len);
        frame[7] = static_cast<uint8_t>(len >> 8u);
        frame[9] = 0x10;
        seal(frame, 14);
    }
} ic;
uint32_t GoodixSession::Pin::rd32(unsigned off) {
    assert(off == 4);
    return ic.badLevel ? UINT32_MAX : ic.low() ? 0u : 1u;
}
int opd2515_tap_line_low() { return ic.low(); }
constexpr unsigned NSEC_PER_MSEC = 1000000u;
uint64_t mach_absolute_time() { return ic.ms; }
void clock_interval_to_deadline(unsigned ms, unsigned scale, uint64_t *deadline) {
    assert(scale == NSEC_PER_MSEC);
    *deadline = ic.ms + ms;
}
uint32_t gIcResetCnt, gHdrCsumErr, gHdrLenErr;
uint32_t gTapLine, gTapDone, gTapKinds[5], gTapWaits, gTapLost, gTapWakeFails, gTapRefused, gChipSleeps;
uint32_t opd2515_touch_tap_wake = 1, opd2515_touch_dark_sleep = 1;
int opd2515_sensors_get_telemetry(int32_t *, int8_t *, uint8_t *, int32_t *, uint8_t *on, uint8_t *closed) {
    *on = 1;
    *closed = ic.closed;
    return 1;
}
volatile uint32_t gTouchSleeping = 1;
void IOSleep(unsigned ms) { ic.ms += ms; }
void IOLog(const char *, ...) {}
void sm8845_usbcon_printf(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(ic.log, sizeof(ic.log), fmt, args);
    va_end(args);
}
void tapLineFell() { ++gTapLine; }
void opd2515_buttons_wake_by_tap() {
    if (ic.recheckReads) assert(ic.reading && ic.rechecking);
    ++ic.wakes;
}
void opd2515_tap_read_begin() {
    assert(!ic.reading);
    ic.reading = true;
}
void opd2515_tap_read_end() {
    assert(ic.reading && !ic.rechecking);
    ic.reading = false;
    ++ic.ends;
}
void opd2515_tap_finish_recheck() {
    assert(ic.reading && ic.rechecking && gTapLine == gTapDone);
    ic.reading = ic.rechecking = false;
    ++ic.finished;
}
int opd2515_tap_take_resume() {
    assert(ic.reading && ic.rechecking);
    const bool pending = ic.resumePending;
    ic.resumePending = false;
    return pending;
}
int opd2515_tap_set(int on, void (*)()) {
    if (!on) {
        ++ic.disarms;
        if (ic.reading) ic.rechecking = true;
        if (ic.resumeAtDisarm) {
            assert(ic.gestureAcks == 1 && !ic.low());
            ic.resumeAtDisarm = false;
            ic.resumePending = true;
        }
        return ic.failDisarm ? -3 : 0;
    }
    assert(!ic.low());
    ++ic.arms;
    if (ic.failArmRollback) {
        ic.failDisarm = true;
        return -3;
    }
    return 1;
}
bool goodixReset(GoodixSession &, uint8_t *) {
    assert(!ic.reading);
    ++ic.resets;
    ic.reset = true;
    return true;
}
void penSetUpAgain(GoodixSession &) {}
int geni_spi_transfer(GoodixSession::Spi *, const uint8_t *tx, uint8_t *rx, size_t len, int) {
    ++ic.transfers;
    if (ic.transfers == ic.expireAt) ic.ms += 250;
    if (ic.transfers == ic.cancelAt) gTouchSleeping = 0;
    assert(tx[1] == 0 && tx[2] == 1);
    const unsigned addr = 0x10000u + tx[3] * 256u + tx[4];
    if (tx[0] == 0xf0) {
        if (addr == 0x10174) {
            if (len == 11) {
                assert(!rx && !memcmp(tx + 5, "\x00\x00\x04\x84\x88\x00", 6));
                ++ic.sleeps;
                return 0;
            }
            const char *command = opd2515_touch_tap_wake == 2 ? "\xa6\xff\xef\xff\xff" : "\xa6\x7f\xff\xff\xff";
            assert(len == 15 && !rx && !memcmp(tx + 8, command, 5));
            ++ic.commands;
            ic.reset = false;
            return 0;
        }
        assert(len == 6 && !tx[5] && !rx);
        if (addr == 0x10274) {
            ++ic.gestureAcks;
            if (ic.race == Race::GestureAckError || ic.race == Race::ResumeDuringAck) {
                // The first GEST has been replaced while INT is already HIGH.
                // Even the final wake-only ACK may fail again.
                ic.tap();
                if (ic.corruptTap) ic.event[ic.corruptTap] ^= 1;
                if (ic.gestureAcks == 1) ic.resumePending = ic.race == Race::ResumeDuringAck;
                return -1;
            }
            ic.event[0] = 0;
            ++ic.eventClears;
        } else {
            assert(addr == 0x1036c);
            assert(!ic.event[0] && ic.fullReads > ic.clears);
            if (ic.race == Race::ClearError) return -1;
            if (ic.race == Race::DuringClear || ic.race == Race::LostAck) ic.tap();
            if (ic.race == Race::ResetDuringClear) ic.watchdogReset();
            if (ic.race != Race::Stuck) ic.frame[0] = 0;
            ++ic.clears;
            if (ic.race == Race::LostAck) return -1;
        }
        return 0;
    }
    assert(tx[0] == 0xf1 && tx[5] == 255 && tx[6] == 255 && tx[7] == 255);
    rx += 8;
    len -= 8;
    if (addr == 0x10174) {
        assert(len == 8);
        memset(rx, 0, len);
        rx[1] = 0x80;
    } else if (addr == 0x10014) {
        assert(len == 28);
        ++ic.fwReads;
        if (ic.failVersion && !ic.reset) return -1;
        if (ic.race == Race::DuringFirmware && ic.fwReads == 2) ic.tap();
        memset(rx, 0, len);
        if (!ic.reset) {
            memcpy(rx + 10, "GEST", 4);
            seal(rx, 28);
        }
    } else if (addr == 0x10274) {
        assert(len == 42 || len == 8);
        if (ic.rechecking) {
            assert(ic.reading && len == 42 && !ic.wakes);
            ++ic.recheckReads;
        }
        if (len == 8) ++ic.diagnosticReads;
        ++ic.eventReads;
        if (len == 42 && (ic.eventReads <= ic.failedEventReads || ic.eventReads == ic.failEventAt)) return -1;
        memcpy(rx, ic.event, len);
    } else {
        assert(addr == 0x1036c && len <= 4096);
        ic.ms += ic.hbpMs;
        if (ic.race == Race::BadHeaderTap && len == 16) {
            ic.frame[12] ^= 1;
            ic.tap();
        }
        if (len > 16) {
            ++ic.fullReads;
            if (ic.closeDuringRead) ic.closed = true;
            if (ic.race == Race::DuringRead && ic.fullReads == 1) ic.tap();
            if (ic.race == Race::ResetDuringRead) ic.watchdogReset();
            if (ic.race == Race::ReadError) return -1;
            if (ic.race == Race::Slow) ic.ms += 60;
            if (ic.race == Race::NewFrame || ic.race == Race::NewFrameTap) {
                ++ic.frame[4];
                seal(ic.frame, 14);
                if (ic.race == Race::NewFrameTap) {
                    ic.tap();
                    if (ic.corruptTap) ic.event[ic.corruptTap] ^= 1;
                }
            }
        }
        memcpy(rx, ic.frame, len);
    }
    return 0;
}
#define OPD2515_TOUCH_TAP_HOST_TEST
#include "../board/opd2515/package/Opd2515TouchProbe.cpp"
#undef OPD2515_TOUCH_TAP_HOST_TEST

// Direct listen() calls model a controller already armed for a double tap.
void armDouble(GoodixSession &s) {
    s.tap.is = kWaitsForTap;
    s.tap.armedMode = kTapWakeDouble;
}

void testGestureRelease() {
    GoodixSession s;
    TapChip chip{s};
    armDouble(s);
    ic = {};
    ic.releaseAt = 1000;  // A6 ACK, GEST running, INT never released
    assert(!chip.gestures() && !ic.arms && ic.ms <= 64);
    ic = {};
    ic.releaseAt = 46;
    assert(chip.gestures() && ic.arms == 1 && !ic.low() && ic.ms <= 62);
    ic = {};
    ic.uplink();
    tapLineFell();
    assert(chip.listen() && !ic.low() && ic.fullReads == 1 && ic.clears == 1);
    assert(ic.eventReads >= 3 && ic.ends == 1 && !ic.wakes);
    ic = {};
    ic.badLevel = true;
    assert(!chip.gestures() && !ic.arms);
    ic = {};
    ic.tap();
    assert(chip.gestures() && ic.wakes == 1 && ic.arms == 1 && ic.eventClears == 1);
    ic = {};
    ic.race = Race::DuringFirmware;
    assert(chip.gestures() && ic.wakes == 1 && ic.arms == 1 && !ic.low());
    s.tap = {}; // the stuck-line case starts a separate dark session
    ic = {};
    ic.releaseAt = 1000;
    s.tap.dark(chip, true);
    assert(s.tap.refused && s.tap.is == kRunning && ic.reset && !ic.arms);
}

void testFrameRaces() {
    GoodixSession s;
    TapChip chip{s};
    armDouble(s);
    for (bool entry : {false, true}) {
        // A different, checksum-valid frame replaced the peeked header
        // during DMA. Only the independent 42-byte GEST may be ACKed.
        ic = {};
        ic.race = Race::NewFrameTap;
        ic.uplink();
        assert(!(entry ? chip.gestures() : chip.listen()));
        assert(ic.fullReads == 1 && ic.clears == 0 && !ic.ends && !ic.arms);
        assert(ic.wakes == 1 && ic.eventClears == 1 && ic.eventReads == 2);
        s.tap = {};
        armDouble(s);
        ic = {};
        ic.race = Race::BadHeaderTap;
        ic.uplink();
        assert(!(entry ? chip.gestures() : chip.listen()));
        assert(!ic.fullReads && !ic.clears && ic.wakes == 1 && ic.eventClears == 1);
        for (unsigned badSum : {6u, 41u}) {
            s.tap = {};
            armDouble(s);
            ic = {};
            ic.race = Race::NewFrameTap;
            ic.corruptTap = badSum;
            ic.uplink();
            assert(!(entry ? chip.gestures() : chip.listen()));
            assert(ic.fullReads == 1 && !ic.wakes && !ic.clears && !ic.eventClears);
        }
        for (Race race : {Race::DuringRead, Race::DuringClear}) {
            ic = {};
            ic.race = race;
            ic.uplink();
            ic.event[0] = 0x80;  // non-gesture status plus pending uplink
            assert(entry ? chip.gestures() : chip.listen());
            assert(ic.wakes == 1 && ic.clears == 1 && ic.eventClears == 2 && !ic.low());
            assert(chip.listen() && ic.wakes == 1);
        }
    }
    ic = {};
    ic.frame[0] = 0x80;
    ic.frame[4] = 0x10; // new16 GESTURE_DIFF at the full 4096-byte limit
    seal(ic.frame, 16);
    assert(chip.gestures() && ic.fullReads == 1 && ic.clears == 1 && !ic.wakes);
    ic = {};
    ic.uplink();
    ic.race = Race::LostAck;
    assert(!chip.listen() && ic.wakes == 1 && ic.clears == 1 && !ic.ends);
    for (Race race : {Race::NewFrame, Race::Stuck, Race::Slow, Race::ReadError, Race::ClearError}) {
        ic = {};
        ic.race = race;
        ic.uplink();
        assert(!chip.listen() && !ic.ends && !ic.wakes && ic.low());
        assert(ic.clears == (race == Race::Stuck ? 2u : 0u));
        assert(ic.fullReads <= 2 && ic.ms <= 60);
    }
}

void testHbpAckFailure() {
    for (bool readError : {false, true}) {
        GoodixSession s;
        armDouble(s);
        TapChip chip{s};
        ic = {};
        ic.uplink();
        ic.race = Race::ClearError;
        if (readError) ic.failEventAt = 3; // the GEST check just after HBP ACK
        assert(!chip.listen() && !ic.ends && !ic.wakes && !ic.eventClears);
        assert(ic.fullReads == 1 && !ic.clears);
        assert(ic.eventReads == (readError ? 4u : 3u));
    }
}

void testResumeDuringFailedAck(uint32_t mode) {
    opd2515_touch_tap_wake = mode;
    enum class Fault { None, Late, LateMaskFailure, NoPulse, Header, Payload, Cover, Cancel, Expire };
    for (Fault fault : {Fault::None, Fault::Late, Fault::LateMaskFailure, Fault::NoPulse, Fault::Header,
                        Fault::Payload, Fault::Cover, Fault::Cancel, Fault::Expire}) {
        GoodixSession s;
        ic = {};
        tapDark(s);
        assert(s.tap.armedMode == mode && ic.resets == 1);
        const bool late = fault == Fault::Late || fault == Fault::LateMaskFailure;
        ic.race = late || fault == Fault::NoPulse ? Race::GestureAckError : Race::ResumeDuringAck;
        ic.resumeAtDisarm = late;
        ic.failDisarm = fault == Fault::LateMaskFailure;
        ic.tapCode = mode == kTapWakeSingle ? 0x4c : 0xcc;
        memcpy(ic.event, Event(mode == kTapWakeSingle ? 0xcc : 0x4c).d, sizeof(ic.event));
        ic.eventReads = ic.transfers = 0;
        if (fault == Fault::Header) ic.corruptTap = 6;
        if (fault == Fault::Payload) ic.corruptTap = 41;
        if (fault == Fault::Cover) ic.closed = true;
        if (fault == Fault::Cancel) ic.cancelAt = 3;
        if (fault == Fault::Expire) ic.expireAt = 3;
        tapLineFell();
        assert(!ic.low());
        if (fault == Fault::None || late) {
            const unsigned before = ic.disarms;
            tapDark(s);
            assert(ic.disarms == before + 1 && s.tap.cleanupPending == ic.failDisarm);
            ic.failDisarm = false;
            tapDark(s);
            assert(!s.tap.cleanupPending && ic.disarms == before + (fault == Fault::LateMaskFailure ? 2u : 1u));
            assert(ic.wakes == 1 && s.tap.wakeRequested && ic.resets == 1 && ic.arms == 1);
        } else {
            TapChip chip{s, mode};
            assert(!chip.listen() && !ic.wakes);
        }
        assert(ic.eventReads == (fault == Fault::NoPulse ? 1u : 2u));
        assert(!ic.reading && ic.finished == 1 && ic.recheckReads == (fault == Fault::NoPulse ? 0u : 1u));
        assert(ic.gestureAcks == (fault == Fault::None || late || fault == Fault::Cover ? 2u : 1u));
        assert(!ic.resumeAtDisarm && !ic.resumePending && !ic.ends && gTapLine == gTapDone);
        gTouchSleeping = 1;
    }
    opd2515_touch_tap_wake = 1;
}

void testInvalidFrames() {
    GoodixSession s;
    TapChip chip{s};
    armDouble(s);
    for (unsigned len : {0u, 15u, 128u, 4097u, 65535u}) {
        ic = {};
        ic.uplink(len);
        assert(!chip.listen() && !ic.clears && !ic.fullReads && !ic.wakes);
    }
    ic = {};
    ic.uplink();
    ic.frame[12] ^= 1;
    assert(!chip.listen() && !ic.clears && !ic.fullReads);
    ic = {};
    ic.uplink(0x110); // valid legacy length overlaps new16's reset flag
    seal(ic.frame, 16);
    assert(!chip.listen() && !ic.clears && !ic.fullReads && ic.eventReads == 1);
    ic = {};
    ic.watchdogReset();
    assert(!chip.listen() && !ic.eventClears && !ic.wakes);
    assert(ic.eventReads == 1); // confirmed reset, no speculative recheck
    ic = {};
    ic.releaseAt = 500;
    assert(!chip.listen() && !ic.ends && ic.ms <= 20);
    assert(!prepareGoodixRead(s, 0x1036c, SIZE_MAX, 3));
    assert(!prepareGoodixRead(s, 0x1036c, 16, UINT32_MAX));
}

void testWakeDelivery() {
    GoodixSession s;
    TapChip chip{s};
    armDouble(s);
    for (unsigned corruption : {0u, 6u, 41u}) {
        ic = {};
        ic.tap();
        if (corruption) ic.event[corruption] ^= 1;
        tapLineFell();
        assert(chip.listen() && ic.ends == 1 && ic.eventClears == 1);
        assert(ic.wakes == (corruption ? 0u : 1u) && gTapDone == gTapLine);
    }
    ic = {};
    memcpy(ic.event, Event(0x4c).d, 42);
    assert(chip.listen() && ic.ends == 1 && !ic.wakes);
    ic = {};
    ic.tap();
    ic.releaseAt = 1000; // a verified event survives a subsequent release failure
    assert(!chip.listen() && ic.wakes == 1 && !ic.ends);
}

void testDisarmRetry(bool lit) {
    GoodixSession s;
    ic = {};
    opd2515_touch_tap_wake = 1;
    tapDark(s);
    tapDark(s); // stable GEST, retry counter cleared
    assert(s.tap.is == kWaitsForTap && ic.arms == 1);
    ic.disarms = 0;
    ic.failDisarm = true;
    opd2515_touch_tap_wake = 0;
    gTouchSleeping = lit ? 0 : 1;
    for (unsigned i = 0; i < 12; ++i) {
        if (lit) tapLit(s);
        else tapDark(s);
        assert(s.tap.is == kUnknown && s.tap.armedMode == kTapWakeOff);
        assert(ic.resets == 1 && !ic.sleeps && ic.arms == 1);
    }
    assert(ic.disarms == 10);
    ic.failDisarm = false;
    for (unsigned i = 13; i < 50; ++i) {
        if (lit) tapLit(s);
        else tapDark(s);
    }
    assert(s.tap.is == kUnknown && ic.disarms == 10);
    if (lit) tapLit(s);
    else tapDark(s);
    assert(s.tap.is == (lit ? kRunning : kAsleep) && ic.sleeps == (lit ? 0u : 1u));
    assert(ic.disarms == 11 && ic.resets == 2);
    opd2515_touch_tap_wake = 1;
    gTouchSleeping = 1;
}

void testFailedArmCleanup() {
    for (bool sleep : {false, true}) {
        GoodixSession s;
        ic = {};
        opd2515_touch_dark_sleep = sleep;
        ic.failArmRollback = true;
        tapDark(s);
        assert(ic.arms == 1 && s.tap.refused && s.tap.is == kUnknown);
        assert(ic.disarms == 1 && ic.resets == 1 && !ic.sleeps);
        for (unsigned i = 2; i < 100; ++i) {
            tapDark(s);
            assert(s.tap.is == kUnknown && ic.arms == 1 && ic.resets == 1 && !ic.sleeps);
        }
        assert(ic.disarms == 11);
        ic.failDisarm = false;
        tapDark(s);
        assert(s.tap.is == (sleep ? kAsleep : kRunning) && ic.sleeps == unsigned(sleep));
        assert(ic.disarms == 12 && ic.resets == 2);
    }
    opd2515_touch_dark_sleep = 1;
}

void testCleanupDuringWake() {
    // A tap can be delivered during entry before the unmask fails, or
    // during a failed frame drain. Cleanup must continue during wake grace.
    for (bool entry : {true, false}) {
        GoodixSession s;
        ic = {};
        if (entry) {
            ic.tap();
            ic.failArmRollback = true;
        } else {
            tapDark(s);
            ic.uplink();
            ic.race = Race::NewFrameTap;
            ic.failDisarm = true;
        }
        tapDark(s);
        assert(s.tap.wakeRequested && ic.wakes == 1 && s.tap.is == kUnknown);
        const unsigned initial = ic.disarms;
        tapDark(s);
        assert(ic.disarms == initial + 1 && !ic.sleeps && ic.resets == 1);
        ic.failDisarm = false;
        tapDark(s);
        tapDark(s);
        assert(ic.disarms == initial + 2 && ic.arms == 1 && ic.resets == 1 && ic.wakes == 1);
        tapLit(s);
        assert(s.tap.is == kRunning && ic.resets == 2 && !ic.sleeps);
    }

    // Expiring the wake grace period must not restart the rapid retries.
    GoodixSession s;
    ic = {};
    ic.tap();
    ic.failArmRollback = true;
    tapDark(s);
    opd2515_touch_tap_wake = 0;
    for (unsigned poll = 2; poll < 50; ++poll) tapDark(s);
    assert(ic.disarms == 10 && ic.resets == 1 && !ic.sleeps && ic.wakes == 1);
    ic.failDisarm = false;
    tapDark(s);
    assert(s.tap.is == kAsleep && ic.disarms == 11 && ic.sleeps == 1 && ic.wakes == 1);
    opd2515_touch_tap_wake = 1;
}

void testResetDuringDrain() {
    for (auto race : {Race::ResetDuringRead, Race::ResetDuringClear}) {
        GoodixSession s;
        armDouble(s);
        TapChip chip{s};
        ic = {};
        ic.uplink();
        ic.race = race;
        const auto before = gIcResetCnt;
        assert(!chip.listen() && !ic.wakes && !ic.ends && !ic.eventClears);
        assert(ic.eventReads == (race == Race::ResetDuringRead ? 2u : 3u));
        assert(gIcResetCnt == before + 1);
    }
}

void testTransientGestureRead(uint32_t mode) {
    opd2515_touch_tap_wake = mode;
    const uint8_t code = mode == kTapWakeSingle ? 0x4c : 0xcc;
    for (bool entry : {false, true}) {
        GoodixSession s;
        ic = {};
        if (!entry) tapDark(s);
        ic.eventReads = 0;
        ic.failedEventReads = 1;
        ic.tapCode = code;
        ic.tap();
        if (entry) {
            tapDark(s);
        } else {
            TapChip chip{s, mode};
            assert(!chip.listen()); // inspect the event before any recovery reset
        }
        assert(ic.eventReads == 2 && ic.eventClears == 1 && ic.wakes == 1);
        assert(s.tap.wakeRequested && ic.resets == 1 && ic.commands == 1);
        tapLit(s);
    }
    // A retry is a single wake-only transaction with the original deadline.
    enum class Fault { ReadAgain, WrongMode, Corrupt, Cover, Cancel, Expire };
    for (Fault fault : {Fault::ReadAgain, Fault::WrongMode, Fault::Corrupt, Fault::Cover, Fault::Cancel, Fault::Expire}) {
        GoodixSession s;
        ic = {};
        s.tap.is = kWaitsForTap;
        s.tap.armedMode = mode;
        TapChip chip{s, mode};
        ic.failedEventReads = fault == Fault::ReadAgain ? 2 : 1;
        ic.tapCode = code;
        if (fault == Fault::WrongMode) ic.tapCode = code == 0xcc ? 0x4c : 0xcc;
        ic.tap();
        if (fault == Fault::Corrupt) ic.event[41] ^= 1;
        if (fault == Fault::Cover) ic.closed = true;
        if (fault == Fault::Cancel) ic.cancelAt = 2;
        if (fault == Fault::Expire) ic.expireAt = 2;
        assert(!chip.listen() && !ic.wakes && !ic.ends && ic.eventReads == 2);
        assert(ic.eventClears == (ic.closed ? 1u : 0u));
        gTouchSleeping = 1;
    }
    opd2515_touch_tap_wake = 1;
}

void testRecheckCompletion() {
    for (bool matched : {false, true}) {
        GoodixSession s;
        ic = {};
        tapDark(s);
        ic.failedEventReads = ic.eventReads + 1;
        if (matched) ic.tap();
        tapLineFell();
        TapChip chip{s};
        assert(!chip.listen() && ic.wakes == unsigned(matched));
        assert(!ic.resumePending && !ic.reading && ic.recheckReads == 1 && ic.finished == 1);
        assert(gTapLine == gTapDone);
    }
    for (bool lit : {false, true}) {
        GoodixSession s;
        ic = {};
        tapDark(s);
        if (lit) tapLit(s);
        else {
            ic.closed = true;
            tapDark(s);
        }
        assert(s.tap.is == (lit ? kRunning : kAsleep) && ic.sleeps == unsigned(!lit));
        assert(!ic.reading && !ic.finished && !ic.recheckReads);
    }
}

void testLateGesture() {
    for (bool entry : {false, true}) {
        GoodixSession s;
        TapChip chip{s};
        armDouble(s);
        ic = {};
        ic.uplink();
        ic.race = Race::NewFrameTap;
        // Two 14 ms reads exceed listen's 20 ms. Use two 28 ms reads
        // for the same race in the 50 ms entry window.
        ic.hbpMs = entry ? 28u : 14u;
        assert(!(entry ? chip.gestures() : chip.listen()));
        assert(ic.ms == (entry ? 70u : 28u) && ic.fullReads == 1 && !ic.clears);
        assert(ic.eventReads == 2 && ic.eventClears == 1 && ic.wakes == 1);
    }
    // The deadline exception never overrides a display-on cancellation,
    // including one that arrives during the final 42-byte transfer.
    for (unsigned at : {3u, 4u}) {
        GoodixSession s;
        TapChip chip{s};
        armDouble(s);
        ic = {};
        ic.uplink();
        ic.race = Race::NewFrameTap;
        ic.hbpMs = 14;
        ic.cancelAt = at;
        assert(!chip.listen() && ic.transfers == at && !ic.clears && !ic.eventClears && !ic.wakes);
        gTouchSleeping = 1;
    }
    // Even the one late transfer after a long HBP burst has a deadline.
    GoodixSession s;
    TapChip chip{s};
    armDouble(s);
    ic = {};
    ic.uplink();
    ic.race = Race::NewFrameTap;
    ic.hbpMs = 14;
    ic.expireAt = 4;
    assert(!chip.listen() && ic.transfers == 4 && !ic.eventClears && !ic.wakes);
}

void testWakeWait() {
    for (bool entry : {false, true}) {
        for (bool timeout : {false, true}) {
            GoodixSession s;
            TapChip chip{s};
            if (!entry) armDouble(s);
            ic = {};
            ic.uplink();
            ic.race = Race::NewFrameTap;
            s.tap.dark(chip, true);
            const unsigned initial = entry ? 1u : 0u;
            assert(ic.wakes == 1 && ic.resets == initial && ic.commands == initial);
            ic.frame[0] = 0;
            ic.race = Race::None;
            const unsigned polls = timeout ? 14u : 1u;
            for (unsigned i = 0; i < polls; ++i) {
                IOSleep(200);
                s.tap.dark(chip, true);
                assert(ic.resets == initial && ic.commands == initial && ic.wakes == 1);
            }
            if (timeout) {
                IOSleep(200);
                s.tap.dark(chip, true);
                assert(ic.resets == initial + 1 && ic.commands == initial + 1);
                assert(s.tap.is == kWaitsForTap && !s.tap.wakeRequested && !s.tap.waking);
            }
            gTouchSleeping = 0;
            s.tap.lit(chip);
            assert(s.tap.is == kRunning && !s.tap.wakeRequested && !s.tap.waking && ic.wakes == 1);
            gTouchSleeping = 1;
        }
    }
}

void testTransferBudget() {
    // GEST entry adds command, ACK, firmware to the seven drain transfers
    // (event, HBP header, burst, event, HBP ACK, event, firmware).
    for (bool entry : {false, true}) {
        for (bool cancel : {false, true}) {
            for (unsigned at = 1; at <= (entry ? 10u : 7u); ++at) {
                GoodixSession s;
                TapChip chip{s};
                armDouble(s);
                ic = {};
                ic.uplink();
                if (cancel) ic.cancelAt = at;
                else ic.expireAt = at;
                assert(!(entry ? chip.gestures() : chip.listen()));
                // Only a dark-screen drain timeout gets a final GEST read.
                const bool finalRead = !cancel && (!entry || at > 3u);
                assert(ic.transfers == at + static_cast<unsigned>(finalRead) && !ic.arms && !ic.ends && !ic.wakes);
                gTouchSleeping = 1;
            }
        }
    }
    GoodixSession s;
    TapChip chip{s};
    armDouble(s);
    ic = {};
    ic.uplink();
    ic.race = Race::NewFrameTap;
    ic.expireAt = 3;
    assert(!chip.listen() && ic.transfers == 5 && !ic.clears && ic.eventClears == 1 && ic.wakes == 1);
    ic = {};
    ic.tap();
    ic.cancelAt = 1;
    assert(!chip.listen() && ic.transfers == 1 && !ic.eventClears && !ic.wakes);
    assert(!chip.gestures() && ic.transfers == 1);
    gTouchSleeping = 1;
}

void testPreReset() {
    GoodixSession s;
    TapChip chip{s};
    gTouchSleeping = 0;
    ic = {};
    armDouble(s);
    ic.tap();
    s.tap.lit(chip);
    assert(ic.reset && s.tap.is == kRunning && !ic.eventClears && !ic.wakes);
    assert(ic.diagnosticReads == 1 && ic.fwReads == 2); // includes the normal post-reset scan
    assert(strstr(ic.log, "[touch-tap] pre-reset fw=GEST 0x10274 ok=1 hdr=20 00 00 00 cc lvl=0"));
    ic = {};
    armDouble(s);
    ic.failVersion = true;
    s.tap.lit(chip);
    assert(ic.reset && !ic.eventReads && ic.fwReads == 2);
    for (Race race : {Race::None, Race::NewFrameTap}) {
        gTouchSleeping = 1;
        ic = {};
        armDouble(s);
        ic.race = race;
        if (race == Race::None) ic.tap();
        else ic.uplink();
        s.tap.dark(chip, true);
        assert(ic.wakes == 1 && ic.eventClears == 1 && !ic.clears && !ic.arms && !ic.reset);
        gTouchSleeping = 0;
        s.tap.lit(chip);
        assert(ic.reset && !ic.diagnosticReads && ic.fwReads == 1 && !s.tap.wakeRequested);
    }
    gTouchSleeping = 1;
}

void testSingleTapDrain() {
    opd2515_touch_tap_wake = 2;
    for (bool entry : {false, true}) {
        for (Race race : {Race::DuringRead, Race::DuringClear, Race::NewFrameTap, Race::BadHeaderTap, Race::LostAck}) {
            GoodixSession s;
            ic = {};
            if (!entry) {
                tapDark(s);
                assert(s.tap.armedMode == kTapWakeSingle && ic.arms == 1);
            }
            ic.race = race;
            ic.tapCode = 0x4c;
            ic.uplink();
            tapDark(s); // no ISR: INT low or an event during GEST entry
            assert(ic.wakes == 1 && ic.eventClears == 1 && s.tap.wakeRequested);
            assert(ic.commands == 1 && ic.resets == 1);
            tapDark(s);
            assert(ic.wakes == 1 && ic.commands == 1 && ic.resets == 1);
            tapLit(s);
            assert(s.tap.is == kRunning && !s.tap.wakeRequested && !ic.diagnosticReads);
        }
    }

    // A final read after a failed HBP burst may only acknowledge the
    // matching gesture with both checksums valid.
    for (unsigned corrupt : {0u, 6u, 41u}) {
        GoodixSession s;
        ic = {};
        tapDark(s);
        ic.race = Race::NewFrameTap;
        ic.tapCode = corrupt ? 0x4c : 0xcc;
        ic.corruptTap = corrupt;
        ic.uplink();
        TapChip chip{s, kTapWakeSingle};
        assert(!chip.listen() && !ic.wakes && !ic.eventClears && !ic.clears);
    }

    for (bool closed : {false, true}) {
        GoodixSession s;
        ic = {};
        tapDark(s);
        ic.race = Race::DuringRead;
        ic.tapCode = 0x4c;
        ic.closeDuringRead = closed;
        ic.uplink();
        // A double tap preceding the matching single tap must not mask it.
        memcpy(ic.event, Event(0xcc).d, sizeof(ic.event));
        tapDark(s);
        assert(ic.wakes == (closed ? 0u : 1u) && ic.eventClears == 2);
        if (closed) {
            tapDark(s);
            assert(s.tap.is == kAsleep && ic.sleeps == 1);
        }
        tapLit(s);
    }

    GoodixSession s;
    ic = {};
    tapDark(s);
    ic.tap();  // double tap while waiting for a single tap
    tapDark(s);
    assert(ic.wakes == 0 && s.tap.armedMode == kTapWakeSingle);
    ic.tapCode = 0x4c;
    ic.tap();
    opd2515_touch_tap_wake = 1; // the pending event belongs to the previously armed mode
    tapDark(s);
    assert(ic.wakes == 1 && ic.commands == 1);
    tapLit(s);
}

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

// Both HBP layouts can report a zero-length reset when leaving GEST.
// Even a sequence/length byte equal to the double-tap code is not a gesture.
void testHbpResetAfterGestures() {
    for (const auto layout : {kHbpProtoLegacy14, kHbpProtoNew16}) {
        uint8_t frame[42] = {0x80u};
        if (layout == kHbpProtoLegacy14) {
            frame[4] = 0xccu;
            frame[9] = 0x80u;
            seal(frame, 14);
        } else {
            frame[7] = 0x01u;
            seal(frame, 16);
        }
        GoodixHbpProto detected = kHbpProtoAuto;
        const auto header = parseGoodixHbpHeader(frame, detected, 3092u);
        assert(detected == layout && header.status == kHbpHdrOk && header.hasReset && header.frameLen == 0);
        assert(tapOf(frame) == Tap::kNothing);
    }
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

    bool lineOff() { line = false; return true; }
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
            // Even at the first deferred retry, a failed read must leave
            // GPIO55 disarmed. A held LOW would abort the next PSCI sleep.
            if (i == 10u) assert(t.tap.is == kUnknown && !t.chip.line);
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
    testDisarmRetry(false);
    testDisarmRetry(true);
    testFailedArmCleanup();
    testCleanupDuringWake();
    testResetDuringDrain();
    testTransientGestureRead(kTapWakeDouble);
    testTransientGestureRead(kTapWakeSingle);
    testRecheckCompletion();
    testLateGesture();
    testWakeWait();
    testGestureRelease();
    testFrameRaces();
    testHbpAckFailure();
    testResumeDuringFailedAck(kTapWakeDouble);
    testResumeDuringFailedAck(kTapWakeSingle);
    testInvalidFrames();
    testWakeDelivery();
    testTransferBudget();
    testPreReset();
    testCommand();
    testSleepCommand();
    testFirmwareName();
    testEvents();
    testHbpResetAfterGestures();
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
    testSingleTapDrain();
    printf("touch_tap_host_test: ALL PASSED (GEST release, HBP races, deadlines, pre-reset, single/double tap, Hall guard, dark sleep, pen, reset recovery)\n");
    return 0;
}
