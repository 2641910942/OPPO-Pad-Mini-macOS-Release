// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515PmicIrqProto.h. The expected words are written down from the Linux drivers of the same hardware, not computed with the
// code under test: drivers/spmi/spmi-pmic-arb.c (pmic_arb_fmt_cmd_v2, pmic_arb_read_apid_map_v5), drivers/irqchip/qcom-pdc.c (enum pdc_irq_config_bits,
// IRQ_i_CFG_IRQ_ENABLE), drivers/rtc/rtc-pm8xxx.c (pmk8350 registers).
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <initializer_list>
#include <string.h>
#include "../board/opd2515/package/Opd2515PmicIrq.h"
#include "../board/opd2515/package/Opd2515PmicIrqProto.h"

using namespace opd2515_pmic_irq;

// Run the production attach, mask, MMIO and callback paths. Trigger changes
// latch immediately, enabling latches later, and both can race a real edge.
static uint8_t gpio, pdc, dist, spiCfg;
static volatile uint8_t *gPdcVa = &pdc, *gDist = &dist;
static uint32_t gPdcVer = 0x30200u;
struct Line {
    uint32_t id, cfg, bit, word, enable, level;
    uint64_t addr;
};
constexpr Line cover{755, 0x330, 1u << 19, 0x5c, 0x10f, 0, 0xf158000};
constexpr Line plug{758, 0x33c, 1u << 22, 0x5c, 0x10a, 1, 0xf13d000};
constexpr Line tap{538, 0x3e8, 1u << 26, 0x40, 0x10a, 1, 0xf137000};
enum class Failure { None, Attach, Mask, Rwp, Active, Intr, Pdc, Disable, Enable, Unmask, RestoreIntr, RestorePdc,
                     MapSpi, SpiEdge };
struct Hardware {
    Line pin;
    uint32_t config = 0x104, intr = 0x41, pending = 2, clears = 0, flushes = 0;
    uint32_t spi = UINT32_MAX;
    unsigned spiWrites = 0, spiMaps = 0;
    bool spiPosted = false, changeSiblings = false, ignoreRestore = false;
    unsigned changes = 0, attaches = 0, callbacks = 0, logs = 0, watches = 0;
    unsigned tapLogs = 0;
    char tapLog[192] = {};
    uint32_t icfg = 2u << 20, enabled = 1u << 26;
    bool masked = false, rwp = false, active = false, settled = false;
    bool beforeEnable = false, enablePending = true, pendingAtUnmask = false, deferIrq = false;
    bool duringSettle = false, afterSample = false, afterClear = false, resumeAtSnapshot = false;
    Failure fail = Failure::None;
    void (*handler)(void *) = nullptr;
    void *ctx = nullptr;
};
static Hardware hw{};

// Exercise the real ADT property sizes, /arm-io translation and bounds checks.
struct OSData {
    const void *bytes;
    unsigned size;
    const void *getBytesNoCopy() const { return bytes; }
    unsigned getLength() const { return size; }
};
constexpr int gIODTPlane = 0;
static uint64_t pdcReg[] = {0x220000, 0x10000, 0x0c9600f0, 0xf8};
static const char compatible[] = "qcom,alor-pdc\0qcom,pdc";
static OSData pdcRanges{pdcReg, sizeof(pdcReg)}, pdcIds{compatible, sizeof(compatible)};
struct IORegistryEntry {
    OSData *reg, *ids;
    static IORegistryEntry *fromPath(const char *path, int) {
        static const uint64_t bus[] = {0, 0x0b000000, 0x0d000000};
        static OSData ranges{bus, sizeof(bus)};
        static IORegistryEntry soc{&ranges, nullptr}, node{&pdcRanges, &pdcIds};
        if (!strcmp(path, "/arm-io")) return &soc;
        assert(!strcmp(path, "/arm-io/pdc"));
        return &node;
    }
    OSData *getProperty(const char *key) {
        if (!strcmp(key, "compatible")) return ids;
        assert(!strcmp(key, ids ? "reg" : "ranges"));
        return reg;
    }
    void release() {}
};
#define OSDynamicCast(type, value) static_cast<type *>(value)

static volatile uint8_t *map(uint64_t addr, uint64_t size, bool write) {
    if (addr == 0x0b220000) {
        assert(size == 0x2000 && write);
        return &pdc;
    }
    if (addr == 0x1796012c) {
        assert(hw.pin.id == tap.id && size == 4 && write);
        ++hw.spiMaps;
        return hw.fail == Failure::MapSpi ? nullptr : &spiCfg;
    }
    assert(addr == hw.pin.addr && size == 0x10 && write);
    return &gpio;
}
static uint32_t rd(volatile uint8_t *base, uint32_t off) {
    if (base == &spiCfg) {
        assert(hw.pin.id == tap.id && !off && !hw.rwp && !hw.active);
        hw.spiPosted = false;
        return hw.spi;
    }
    if (base == gDist) {
        if (!hw.masked) {
            assert(hw.pin.id == 538 && !hw.rwp && !hw.active);
            if (off == 0xc84) return hw.icfg;
            if (off == 0x140) return hw.enabled;
            assert(off == 0x240);
            return hw.pending;
        }
        assert(hw.masked);
        if (off == 0) {
            if (hw.fail == Failure::Rwp) return 1u << 31;
            if (!hw.rwp) return 0;
            hw.rwp = false;
            return 1u << 31;
        }
        assert(!hw.rwp);
        if (off == 0x300 + hw.pin.word) {
            if (hw.fail == Failure::Active) return hw.pin.bit;
            if (!hw.active) return 0;
            hw.handler(hw.ctx);  // boot interrupt completes just before EOI
            hw.active = false;
            return hw.pin.bit;
        }
        assert(off == 0x200 + hw.pin.word && !hw.active);
        if (hw.flushes < hw.clears) ++hw.flushes;
        return hw.pending;
    }
    if (base == gPdcVa) {
        assert(off == hw.pin.cfg);
        if (hw.fail == Failure::Pdc) return UINT32_MAX;
        return hw.config;
    }
    assert(base == &gpio);
    if (off == 8) return hw.fail == Failure::Intr ? UINT32_MAX : hw.intr;
    assert(off == 4);
    if (hw.resumeAtSnapshot) {
        hw.resumeAtSnapshot = false;
        assert(hw.pin.level == 1 && opd2515_tap_should_wake());
        opd2515_tap_resume_pulse();
        opd2515_tap_resume_pulse();
    }
    const auto before = hw.pin.level;
    if (hw.afterSample && hw.settled) {
        hw.afterSample = false;
        hw.pin.level ^= 1;
        hw.pending |= hw.pin.bit;
    }
    return before;
}
static void wr(volatile uint8_t *base, uint32_t off, uint32_t value) {
    assert(hw.masked && !hw.rwp && !hw.active && hw.flushes == hw.clears && !hw.spiPosted);
    ++hw.changes;
    if (base == &spiCfg) {
        assert(hw.pin.id == tap.id && !off && ((value ^ hw.spi) & ~tap.bit) == 0);
        ++hw.spiWrites;
        hw.spiPosted = true;
        if ((value & tap.bit) ? hw.ignoreRestore : hw.fail == Failure::SpiEdge) return;
        hw.spi = value;
    } else if (base == gDist) {
        assert(off == 0x280 + hw.pin.word && value == hw.pin.bit);
        ++hw.clears;
        hw.pending &= ~value; // W1C, preserve neighbours
        if (hw.afterClear && hw.settled) {
            hw.afterClear = false;
            hw.pin.level ^= 1;
            hw.pending |= value;
        }
    } else if (base == &gpio) {
        assert(off == 8 && ((value ^ hw.intr) & ~128u) == 0);
        if (hw.fail != Failure::RestoreIntr) hw.intr = value;
    } else {
        assert(base == gPdcVa && off == hw.pin.cfg);
        if (value == hw.pin.enable) {
            assert(hw.config == (value & ~8u) && hw.pending == 2 && hw.clears > 0);
            if (hw.pin.id == tap.id) assert(!(hw.spi & tap.bit));
            if (hw.beforeEnable) hw.pin.level = 0;
            if (hw.changeSiblings) hw.spi ^= 0x80000001u;
            if (hw.fail == Failure::Enable) return;
        } else {
            assert(value == 0x104 || value == (hw.pin.enable & ~8u));
            if (value == 0x104 ? hw.fail == Failure::RestorePdc : hw.fail == Failure::Disable) return;
            hw.pending |= hw.pin.bit;
            hw.settled = false;
        }
        hw.config = value;
    }
}
static int armcpu_spi_attach(uint32_t id, bool edge, void (*handler)(void *), void *ctx, uint32_t *, uint64_t *) {
    assert(id == hw.pin.id && edge && !hw.handler);
    ++hw.attaches;
    if (hw.fail == Failure::Attach) return -1;
    hw.handler = handler;
    hw.ctx = ctx;
    hw.active = true;
    return 0;
}
static void dispatchPending() {
    assert(!hw.masked && (hw.pending & hw.pin.bit));
    hw.pending &= ~hw.pin.bit;
    hw.handler(hw.ctx);
}
static int armcpu_spi_mask(uint32_t id, bool masked) {
    assert(id == hw.pin.id && hw.handler);
    if (masked) {
        if (hw.fail == Failure::Mask) return -1;
        hw.masked = hw.rwp = true;
    } else {
        assert(hw.masked && !hw.active && hw.settled && hw.flushes == hw.clears);
        if (hw.fail == Failure::Unmask) return -1;
        if (hw.pendingAtUnmask) hw.pending |= hw.pin.bit;
        hw.masked = false;
        if (!hw.deferIrq && (hw.pending & hw.pin.bit)) dispatchPending();
    }
    return 0;
}
static uint64_t armcpu_spi_count(uint32_t id) {
    assert(id == 538);
    return 4294967301ULL;
}
static void IODelay(unsigned us) {
    assert(us == 20 && hw.masked && !hw.active && hw.config == hw.pin.enable);
    hw.settled = true;
    if (hw.enablePending) hw.pending |= hw.pin.bit;
    if (hw.duringSettle) hw.pin.level ^= 1;
}
static int opd2515_fastchg_plug_watch(int on) {
    if (on) ++hw.watches;
    else if (hw.watches) --hw.watches;
    return on;
}
static void sm8845_usbcon_printf(const char *fmt, ...) {
    if (strstr(fmt, "[pmic] plug disarm hits=")) ++hw.logs;
    if (hw.pin.id != tap.id) return;
    va_list args;
    va_start(args, fmt);
    const int len = vsnprintf(hw.tapLog, sizeof(hw.tapLog), fmt, args);
    va_end(args);
    assert(len > 0 && static_cast<size_t>(len) < sizeof(hw.tapLog));
    ++hw.tapLogs;
}
#define OPD2515_PMIC_IRQ_HOST_TEST
#include "../board/opd2515/package/Opd2515PmicIrq.cpp"
#undef OPD2515_PMIC_IRQ_HOST_TEST
#undef OSDynamicCast

static void tapFell() { ++hw.callbacks; }
static WakePin &reset(Line line) {
    static const WakePin original[] = {gCover, gPlug, gTap};
    gCover = original[0];
    gPlug = original[1];
    gTap = original[2];
    gTapSpiCfg = nullptr;
    hw = Hardware{line};
    return line.id == 755 ? gCover : line.id == 758 ? gPlug : gTap;
}
static int enable(int on) {
    if (hw.pin.id == 755) return opd2515_cover_set(on);
    if (hw.pin.id == 758) return opd2515_plug_wake_set(on);
    return opd2515_tap_set(on, tapFell);
}
static void testCoverLevel() {
    reset(cover);
    assert(!opd2515_cover_closed(0) && !gCover.va);
    assert(opd2515_cover_closed(1) && gCover.va);
    assert(!opd2515_cover_should_wake() && !hw.attaches && !hw.changes);
    hw.pin.level = 1;
    assert(!opd2515_cover_closed(0));
    assert(enable(1) && opd2515_cover_should_wake() == OpdPmicCover);
    hw.pin.level = UINT32_MAX;
    assert(!opd2515_cover_should_wake() && !opd2515_cover_closed(0));
    hw.pin.level = 1;
    assert(opd2515_cover_should_wake() == OpdPmicCover);
    hw.pin.level = 0;
    assert(opd2515_cover_closed(0) && !opd2515_cover_should_wake());
    assert(!enable(0) && opd2515_cover_closed(0));
}

static void testWakePins() {
    for (auto line : {cover, plug, tap}) {
        WakePin &pin = reset(line);
        assert(enable(1) && !hw.masked && hw.intr == 0xc1 && hw.config == line.enable);
        assert(hw.clears == 2 && hw.flushes == 2 && hw.pending == 2);
        assert(pin.hits == 1 && pin.hitsAtArm == 1 && hw.callbacks == 0);
        assert(opd2515_plug_or_cover_pending() == OpdPmicNone);
        assert(wakePinSet(pin, true) == 0 && hw.attaches == 1 && hw.clears == 2);
        if (line.id == tap.id) hw.pin.level = 0;  // GEST holds it until the frame is cleared
        hw.handler(hw.ctx);
        assert(pin.hits == 2 && hw.callbacks == (line.id == 538 ? 1u : 0u));
        hw.pin.level = line.level;
        hw.intr |= 0x200; // a concurrent change to another field survives
        assert(!enable(0) && hw.masked && hw.intr == 0x241 && hw.config == 0x104);
        assert(hw.pending == 2 && hw.clears == 3 && hw.flushes == 3 && !hw.watches);
        assert(!enable(0) && hw.clears == 3 && hw.logs == (line.id == 758 ? 1u : 0u));
        assert(!opd2515_tap_should_wake() && !opd2515_cover_should_wake() && !opd2515_plug_should_wake());
        assert(enable(1) && hw.attaches == 1 && !hw.masked);
        assert(pin.hitsAtArm == 2 && !opd2515_plug_or_cover_pending());
        assert(!enable(0));
    }
}

static void testEdges() {
    for (auto line : {cover, plug, tap}) {
        // A matching transition before, across, or just after the last ICPENDR
        // reaches its consumer once, even if unmask dispatches synchronously.
        for (unsigned when = 0; when < 3; ++when) {
            WakePin &pin = reset(line);
            hw.duringSettle = when == 0;
            hw.afterSample = when == 1;
            hw.afterClear = when == 2;
            assert(enable(1));
            assert(hw.clears == (when == 0 ? 1u : 2u) && hw.pending == 2);
            assert(pin.hitsAtArm == 1 && pin.hits == 2);
            if (line.id == 538) {
                assert(opd2515_tap_should_wake() == OpdPmicTap && hw.callbacks == 1);
                assert(opd2515_plug_or_cover_pending() == OpdPmicNone);
            } else {
                if (line.id == 758) hw.pin.level = 1;  // short pulse already gone
                assert(opd2515_plug_or_cover_pending() == (line.id == 755 ? OpdPmicCover : OpdPmicPlug));
            }
            assert(!enable(0) && hw.masked && !opd2515_plug_or_cover_pending());
        }
        WakePin &pin = reset(line);
        hw.pin.level ^= 1;
        hw.duringSettle = true;  // cover closing, or a rising plug/tap line
        assert(enable(1) && !opd2515_plug_or_cover_pending() && !hw.callbacks);
        assert(pin.hits == (line.id == 755 ? 2u : 1u));
        assert(!enable(0));
    }
    reset(plug);
    assert(enable(1));
    hw.pin.level = 0;
    assert(opd2515_plug_or_cover_pending() == OpdPmicPlug);
    assert(!enable(0));
}

static void testPdcRanges() {
    reset(tap);
    assert(mapPdc(false) == &pdc);
    pdcRanges.size = 2 * sizeof(uint64_t);  // only the legacy PDC range
    assert(mapPdc(false) == &pdc && !enable(1));
    pdcRanges.size = sizeof(pdcReg);
    pdcIds = {"qcom,pdc-bad", sizeof("qcom,pdc-bad")};
    assert(!mapPdc(false) && !enable(1));
    pdcIds = {"other\0qcom,pdc", sizeof("other\0qcom,pdc")};
    pdcReg[1] = 0x1fff;
    assert(!mapPdc(false) && !enable(1));
    pdcReg[1] = 0x10000;
    pdcReg[3] = 0x3f;  // only three of the four spi_cfg bytes
    assert(!enable(1));
    pdcReg[3] = UINT64_MAX;
    assert(!enable(1));
    pdcReg[3] = 0xf8;
    pdcReg[2] = 0x0c960130;  // starts past the word
    assert(!enable(1) && !hw.spiMaps && !hw.attaches && !hw.changes);
    pdcReg[2] = 0x0c9600f0;
    hw.fail = Failure::MapSpi;
    assert(!enable(1) && hw.spiMaps == 1 && !hw.attaches && !hw.changes);
    hw.fail = Failure::None;
    assert(enable(1) && !enable(0) && enable(1) && !enable(0) && hw.spiMaps == 2);
    pdcIds = {compatible, sizeof(compatible)};
}

static void testTapTelemetry() {
    reset(tap);
    auto check = [](int on, int expected, const char *line) {
        const unsigned before = hw.tapLogs;
        assert(enable(on) == expected);
        assert(hw.tapLogs == before + 1 && !strncmp(hw.tapLog, line, strlen(line)));
        assert(strstr(hw.tapLog, " spi=4294967301 pdc=") && strstr(hw.tapLog, " diag=0x00\r\n"));
    };

    gDist = nullptr;
    check(1, 0, "[pmic] tap arm rc=-1 on=0 ready=0 hits=0/0 lvl=-1 ");
    gDist = &dist;
    hw.fail = Failure::MapSpi;
    check(1, 0, "[pmic] tap arm rc=-2 on=0 ready=0 hits=0/0 lvl=-1 ");
    hw.fail = Failure::Attach;  // attach returns -1, wakePinSet returns -3
    check(1, 0, "[pmic] tap arm rc=-3 on=0 ready=0 hits=0/0 lvl=-1 ");
    assert(gTap.rc == -1);
    hw.fail = Failure::None;
    check(2, 1, "[pmic] tap arm rc=0 on=1 ready=1 hits=1/1 lvl=1 ");
    assert(strstr(hw.tapLog, "lvl=1 spi=4294967301 pdc=0x10a scfg=0 icfg=2 en=1 pend=0"));
    hw.pin.level = 0;
    hw.handler(hw.ctx);
    hw.ignoreRestore = true;
    check(0, -3, "[pmic] tap disarm rc=-3 on=1 ready=0 hits=2/1 lvl=0 ");
    assert(strstr(hw.tapLog, "lvl=0 spi=4294967301 pdc=0x10a scfg=0 icfg=2 en=1 pend=0"));
    assert(gTap.rc == 0 && hw.callbacks == 1);
    hw.ignoreRestore = false;
    check(0, 0, "[pmic] tap disarm rc=0 on=0 ready=0 hits=2/1 lvl=-1 ");
}

static void testTapSpiCfg() {
    reset(tap);
    assert(enable(1) && hw.spi == 0xfbffffffu && hw.spiWrites == 1 && !hw.spiPosted);
    hw.spi ^= 0x80000001u; // two other SPIs changed while armed
    assert(!enable(0) && hw.spi == 0x7ffffffeu && hw.spiWrites == 2 && !hw.spiPosted);

    reset(tap);
    hw.spi = 0x81375002u;  // already edge-triggered
    assert(enable(1) && hw.spi == 0x81375002u);
    assert(!enable(0) && hw.spi == 0x81375002u && !hw.spiWrites);
    assert(enable(1));
    hw.spi |= tap.bit | 1u;
    assert(!enable(0) && hw.spi == 0x81375003u && hw.spiWrites == 1 && !hw.spiPosted);

    for (auto fault : {Failure::Enable, Failure::Unmask}) {
        WakePin &pin = reset(tap);
        hw.changeSiblings = true;
        hw.fail = fault;
        assert(!enable(1) && !pin.ready && !pin.on && hw.masked && !hw.callbacks);
        assert(hw.spi == 0x7ffffffeu && hw.spiWrites == 2 && !hw.spiPosted);
    }
    reset(tap);
    hw.fail = Failure::SpiEdge;
    assert(!enable(1) && hw.masked && hw.spi == UINT32_MAX && !hw.spiPosted && !gTap.ready);
    assert(hw.config == 0x104 && hw.intr == 0x41 && hw.pending == 2);

    reset(tap);
    assert(enable(1));
    hw.ignoreRestore = true;
    assert(enable(0) == -3 && gTap.on && !gTap.ready && hw.masked && hw.spi == 0xfbffffffu);
    assert(enable(1) == -3 && !gTap.ready);  // retry restore before replacing the snapshot
    hw.ignoreRestore = false;
    assert(enable(1) && hw.attaches == 1 && hw.spi == 0xfbffffffu);
    assert(!enable(0) && !gTap.on && hw.spi == UINT32_MAX);

    for (auto fault : {Failure::Enable, Failure::Unmask}) {
        reset(tap);
        hw.fail = fault;
        hw.ignoreRestore = true;
        assert(enable(1) == -3 && gTap.on && !gTap.ready && hw.masked && hw.spi == 0xfbffffffu);
        assert(opd2515_tap_cleanup_pending());
        assert(enable(0) == -3 && gTap.on && !hw.callbacks && !opd2515_tap_should_wake());
        assert(opd2515_tap_cleanup_pending());
        hw.ignoreRestore = false;
        assert(enable(0) == 0 && !gTap.on && hw.spi == UINT32_MAX && !hw.spiPosted);
        assert(!opd2515_tap_cleanup_pending());
        assert(hw.config == 0x104 && hw.intr == 0x41 && hw.attaches == 1);
    }
}

static void testTapHandoff() {
    for (bool alreadyLow : {true, false}) {
        for (bool pending : {false, true}) {
            WakePin &pin = reset(tap);
            // GEST has a frame before our first GPIO sample or just before
            // PDC enable. In either case there may be no pending interrupt.
            if (alreadyLow) {
                hw.pin.level = 0;
                hw.pending |= tap.bit;
            } else {
                hw.beforeEnable = true;
            }
            hw.enablePending = pending;
            assert(enable(1) && pin.ready && hw.pending == 2 && !hw.masked);
            assert(hw.callbacks == 1 && pin.hits == pin.hitsAtArm + 1);
            assert(hw.clears == 1);  // leave a latched interrupt for unmask
            assert(enable(1) && hw.callbacks == 1);
            assert(!enable(0) && !pin.ready);
        }
    }
    reset(tap);
    hw.beforeEnable = true;
    hw.enablePending = false;
    hw.pendingAtUnmask = true;  // delivered after the software pending check
    assert(enable(1) && hw.callbacks == 1 && !enable(0));
    reset(tap);
    hw.pin.level = 0;
    hw.fail = Failure::Unmask;
    assert(!enable(1) && !hw.callbacks && !gTap.ready);
}

static void testDeferredTapIrq() {
    for (bool alreadyLow : {false, true}) {
        for (unsigned when = 0; when < 4; ++when) {
            reset(tap);
            hw.pin.level = alreadyLow ? 0 : 1;
            hw.beforeEnable = !alreadyLow;
            hw.enablePending = false;
            hw.pendingAtUnmask = true;
            hw.deferIrq = true;
            assert(enable(1) && hw.callbacks == 1 && hw.pin.level == 0);
            if (when == 0) dispatchPending();  // after arm returned
            opd2515_tap_read_begin();
            if (when == 1) dispatchPending();  // during read
            hw.pin.level = 1;  // Goodix frame cleared
            if (when == 2) dispatchPending();
            opd2515_tap_read_end();
            if (when == 3) dispatchPending();  // even later than the clear
            assert(hw.callbacks == 1 && hw.pending == 2);

            hw.pin.level = 0;
            hw.handler(hw.ctx);
            assert(hw.callbacks == 2);
            opd2515_tap_read_begin();
            hw.pin.level = 1;
            // A third frame arrives between the SPI clear and read_end.
            hw.pin.level = 0;
            hw.handler(hw.ctx);
            opd2515_tap_read_end();
            assert(hw.callbacks == 3);
            opd2515_tap_read_begin();
            hw.handler(hw.ctx);  // a failed SPI read goes straight to disarm
            assert(hw.callbacks == 3);
            assert(!enable(0));
            opd2515_tap_finish_recheck();
            assert(enable(1) && hw.callbacks == 4);  // fresh arm, same low line
            assert(!enable(0));
        }
    }
}

static void testLowAfterClear() {
    reset(tap);
    assert(enable(1));
    hw.pin.level = 0;
    hw.handler(hw.ctx);
    assert(hw.callbacks == 1);
    opd2515_tap_read_begin();
    // The next frame asserted during the clear, without a second SPI.
    hw.pin.level = 1;
    hw.pin.level = 0;
    opd2515_tap_read_end();
    assert(hw.callbacks == 2);
    hw.handler(hw.ctx);
    assert(hw.callbacks == 2);
    assert(!enable(0));
}

static void testTapResume() {
    reset(tap);
    assert(opd2515_tap_level() == -1 && !opd2515_tap_line_low());
    opd2515_tap_sleep_snapshot(0);
    opd2515_tap_resume_pulse();
    assert(!hw.callbacks && !gTap.diag);
    assert(enable(1) && opd2515_tap_level() == 1);
    hw.pin.level = UINT32_MAX;
    assert(opd2515_tap_level() == -1 && !opd2515_tap_line_low());
    hw.pin.level = 1;
    const auto hits = gTap.hits;
    // A latched wake requests a read even if INT has already risen.
    opd2515_tap_resume_pulse();
    opd2515_tap_resume_pulse();
    assert(hw.callbacks == 1 && gTap.hits == hits);
    // An independent PSCI notification can arrive after the last GEST read.
    // INT is already HIGH. Coalesce pulses during that read into one new check.
    opd2515_tap_read_begin();
    opd2515_tap_resume_pulse();
    opd2515_tap_resume_pulse();
    assert(hw.callbacks == 1 && opd2515_tap_level() == 1);
    opd2515_tap_read_end();
    assert(hw.callbacks == 2 && gTap.hits == hits);
    opd2515_tap_resume_pulse();   // still queued
    assert(hw.callbacks == 2);
    opd2515_tap_read_begin();
    hw.pin.level = 0;
    assert(opd2515_tap_line_low());
    hw.handler(hw.ctx);
    opd2515_tap_resume_pulse();
    opd2515_tap_read_end();       // LOW and a resume still need just one check
    assert(hw.callbacks == 3 && gTap.hits == hits + 1);
    opd2515_tap_read_begin();
    hw.pin.level = 1;
    opd2515_tap_read_end();
    assert(hw.callbacks == 3);
    assert(!enable(0));
    opd2515_tap_resume_pulse();
    assert(hw.callbacks == 3);
}

static void testFailedAckHandoff() {
    for (bool late : {false, true}) {
        for (bool failMask : {false, true}) {
            reset(tap);
            assert(enable(1) == 1 && opd2515_tap_level() == 1);
            opd2515_tap_resume_pulse();
            opd2515_tap_read_begin();
            assert(opd2515_tap_read_pending());
            if (late) hw.resumeAtSnapshot = true;
            else opd2515_tap_resume_pulse();
            if (failMask) hw.fail = Failure::Mask;
            assert(enable(0) == (failMask ? -3 : 0) && !hw.resumeAtSnapshot);
            assert(opd2515_tap_cleanup_pending() == failMask);
            assert(opd2515_tap_read_pending()); // route off, resume not taken yet
            assert(opd2515_tap_take_resume() == 1);
            assert(opd2515_tap_read_pending()); // final GEST transfer still owed
            queueTapFrame(true); // a producer passed the ready check before disarm
            assert(!opd2515_tap_take_resume() && hw.callbacks == 1);
            opd2515_tap_finish_recheck();
            assert(!opd2515_tap_read_pending() && opd2515_tap_cleanup_pending() == failMask);
            hw.fail = Failure::None;
            assert(enable(0) == 0 && enable(1) == 1);
            opd2515_tap_resume_pulse();
            assert(hw.callbacks == 2 && enable(0) == 0);
            assert(!opd2515_tap_read_pending() && !opd2515_tap_cleanup_pending());
        }
    }
}

static void testReadWithoutResume() {
    reset(tap);
    assert(enable(1) == 1 && !opd2515_tap_read_pending());
    opd2515_tap_read_begin();
    assert(enable(0) == 0 && !opd2515_tap_cleanup_pending());
    assert(!opd2515_tap_take_resume() && opd2515_tap_read_pending());
    opd2515_tap_finish_recheck(); // the last read found nothing
    assert(!opd2515_tap_read_pending());
    assert(enable(1) == 1);
    opd2515_tap_read_begin();
    opd2515_tap_read_end();
    assert(!opd2515_tap_read_pending());
    assert(enable(0) == 0 && !opd2515_tap_read_pending()); // normal lit / dark-sleep transition
}

static void testTapDisarmFailure() {
    reset(tap);
    gDist = nullptr;  // platform sleep disabled, nothing to disarm
    assert(opd2515_tap_set(0, nullptr) == 0);
    gDist = &dist;
    assert(enable(1) == 1);
    hw.fail = Failure::Mask;
    for (int attempt = 0; attempt < 2; ++attempt) {
        assert(opd2515_tap_set(0, nullptr) == -3);
        assert(gTap.on && !gTap.ready && !hw.masked && hw.config == 0x10a);
        assert(hw.spi == 0xfbffffffu && hw.intr == 0xc1);
        hw.handler(hw.ctx);
        assert(!hw.callbacks);
    }
    hw.fail = Failure::None;
    assert(opd2515_tap_set(0, nullptr) == 0);
    assert(!gTap.on && hw.masked && hw.config == 0x104 && hw.intr == 0x41);
    assert(hw.spi == UINT32_MAX && hw.attaches == 1);
}

static void testTapSnapshots() {
    reset(tap);
    assert(enable(1));
    const unsigned writes = hw.changes;
    hw.icfg |= 3u;
    hw.spi ^= 1u;
    opd2515_tap_sleep_snapshot(0);
    assert(!gTap.diag);
    hw.pin.level = 0;
    hw.pending |= tap.bit;
    opd2515_tap_sleep_snapshot(0);
    assert(gTap.diag == 0x41);
    hw.config ^= 8;
    assert(tapSnapshot().flags(true) == 0x86);
    hw.spi |= tap.bit;
    assert(tapSnapshot().flags(true) == 0x8e);
    hw.icfg = 3;
    assert(tapSnapshot().flags(true) == 0x9e);
    hw.enabled = 1;
    opd2515_tap_sleep_snapshot(1);
    assert(gTap.diag == 0xff && hw.changes == writes && hw.pending == (2 | tap.bit));
    assert(!enable(0) && strstr(hw.tapLog, "pdc=0x102 scfg=1 icfg=0 en=0 pend=1 diag=0xff"));
    hw.pin.level = 1;
    assert(enable(1) && !gTap.diag);
    assert(!enable(0));
}

static void testRollback() {
    for (auto line : {cover, plug, tap}) {
        for (auto failure : {Failure::Attach, Failure::Mask, Failure::Rwp, Failure::Active, Failure::Intr, Failure::Pdc,
                             Failure::Disable, Failure::Enable, Failure::Unmask}) {
            WakePin &pin = reset(line);
            hw.fail = failure;
            const bool cleanup = failure == Failure::Mask || failure == Failure::Rwp || failure == Failure::Active;
            assert(enable(1) == (line.id == tap.id && cleanup ? -3 : 0));
            assert(!pin.ready && !hw.callbacks && !hw.watches);
            assert(opd2515_tap_cleanup_pending() == (line.id == tap.id && cleanup));
            assert(hw.intr == 0x41 && hw.config == 0x104 && hw.pending == 2 && hw.spi == UINT32_MAX);
            if (failure == Failure::Attach || failure == Failure::Mask || failure == Failure::Rwp || failure == Failure::Active)
                assert(!hw.changes);
            hw.fail = Failure::None;
            assert(enable(1) && hw.attaches == (failure == Failure::Attach ? 2u : 1u));
            assert(!opd2515_tap_cleanup_pending());
            assert(!enable(0) && hw.masked && !pin.on && hw.config == 0x104 && hw.intr == 0x41);
        }
        for (auto failure : {Failure::Mask, Failure::Rwp, Failure::Active, Failure::RestoreIntr, Failure::RestorePdc}) {
            WakePin &pin = reset(line);
            assert(enable(1));
            hw.fail = failure;
            assert(enable(0) == (line.id == tap.id ? -3 : 0) && !pin.ready && pin.on && !hw.watches);
            assert(opd2515_tap_cleanup_pending() == (line.id == tap.id));
            assert(!opd2515_tap_should_wake() && !opd2515_cover_should_wake() && !opd2515_plug_should_wake());
            hw.fail = Failure::None;
            assert(enable(1) && !hw.callbacks && hw.attaches == 1);
            assert(!enable(0) && !pin.on && hw.config == 0x104 && hw.intr == 0x41);
            assert(!opd2515_tap_cleanup_pending());
        }
    }
    reset(tap);
    gDist = nullptr;
    assert(!enable(1) && !hw.attaches && !hw.changes);
    gDist = &dist;
    for (auto version : {0x30100u, UINT32_MAX}) {
        gPdcVer = version;
        assert(!enable(1) && !hw.attaches && !hw.changes);
    }
    gPdcVer = 0x30200;
}

int main() {
    testPdcRanges();
    testTapTelemetry();
    testTapSpiCfg();
    testCoverLevel();
    testWakePins();
    testEdges();
    testTapHandoff();
    testDeferredTapIrq();
    testLowAfterClear();
    testTapResume();
    testFailedAckHandoff();
    testReadWithoutResume();
    testTapDisarmFailure();
    testTapSnapshots();
    testRollback();
    // PMIC_ARB_OP_EXT_READL = 1, _EXT_WRITEL = 0: (opc << 27) | (addr & 0xff) << 4 | (bytes - 1)
    assert(cmdRead(0x10u, 1u) == 0x08000100u);
    assert(cmdRead(0xc0u, 6u) == 0x08000c05u);
    assert(cmdRead(0x00u, 8u) == 0x08000007u);
    assert(cmdWrite(0x15u) == 0x00000150u);

    // The same peripheral has a channel for each processor; only one of them owns the interrupts.
    assert(channelServes(0x80000013u, 0x013u, true));
    assert(!channelServes(0x00000013u, 0x013u, true) && channelServes(0x00000013u, 0x013u, false));
    assert(!channelServes(0x80000062u, 0x013u, true));
    assert(!channelServes(0u, 0u, false) && !channelServes(0xffffffffu, 0xfffu, true));   // unused, and a bus that answers with ones

    // Power key and volume up (bits 7 and 6, high while pressed): rising edge. The resin and warm reset bits of the same registers stay.
    EdgeSetup s = edgeSetup({0x03u, 0x03u, 0x01u}, 0xc0u, false);
    assert(s.type == 0xc3u && s.high == 0xc3u && s.low == 0x01u);
    s = edgeSetup({0xc0u, 0x00u, 0xc0u}, 0xc0u, false);   // the boot loader had both keys on release
    assert(s.type == 0xc0u && s.high == 0xc0u && s.low == 0x00u);
    // Volume down (a pin, low while pressed): falling edge only.
    s = edgeSetup({0x01u, 0x01u, 0x01u}, 0x01u, true);
    assert(s.type == 0x01u && s.high == 0x00u && s.low == 0x01u);

    // PDC_LEVEL_HIGH 0b100, PDC_EDGE_FALLING 0b010, PDC_EDGE_DUAL 0b111, enable bit 3 (v3.2); whatever else is in the word stays.
    assert(pdcConfig(0u, kPdcLevelHigh) == 0xcu && pdcConfig(0u, kPdcFalling) == 0xau && pdcConfig(0u, kPdcBothEdges) == 0xfu);
    assert(pdcConfig(0x00000407u, kPdcLevelHigh) == 0x0000040cu);

    // IRQ_i_CFG = 0x110 + 4 * pin. Linux pinctrl-alor.c: GPIO 88 (the cover) is wake pin 136, GPIO 61 (the charge pump) is 139, GPIO 55 (the touch
    // controller) is 182; the live device tree's qcom,pdc-ranges <0 745 38> .. <130 717 12> .. <180 504 9> names their SPIs, the GIC counts those from 32.
    assert(pdcConfigReg(1u) == 0x114u && pdcConfigReg(136u) == 0x330u && pdcConfigReg(139u) == 0x33cu && pdcConfigReg(182u) == 0x3e8u);
    assert(pdcIntid(1u) == 778u && pdcIntid(136u) == 755u && pdcIntid(139u) == 758u && pdcIntid(182u) == 538u);

    // 999 strange interrupts in a row are borne, one of ours in between starts the count again.
    Storm storm;
    for (uint32_t i = 0u; i < 999u; ++i) assert(!storm.step(false));
    assert(!storm.step(true));
    for (uint32_t i = 0u; i < 999u; ++i) assert(!storm.step(false));
    assert(storm.step(false));

    // Two hours later, lowest byte first; and across the end of the counter.
    AlarmBytes a = alarmAt(0x0001f000u, 7200u);   // 0x1f000 + 0x1c20 = 0x20c20
    assert(a.b[0] == 0x20u && a.b[1] == 0x0cu && a.b[2] == 0x02u && a.b[3] == 0x00u);
    a = alarmAt(0xffffffffu, 1u);
    assert(a.b[0] == 0u && a.b[1] == 0u && a.b[2] == 0u && a.b[3] == 0u);

    printf("pmic_irq_host_test: ALL PASS\n");
    return 0;
}
