// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): interrupts of the power management chips (SPMI arbiter v8), so that a sleep ends by itself when the power key is
// pressed or the PMIC's clock alarm fires, instead of the boot core waking ten times a second to look at the key.
//
// Path (live device tree, Linux spmi-pmic-arb.c v8 and qcom-pdc.c): the peripheral latches the edge -> arbiter -> "periph_irq", PDC pin 1
// -> SPI 746. Registers per arbiter channel ("chnls" + 0x200 * apid): 0x100 enable, 0x104 status, 0x108 clear; the pending channels of our
// EE as a bit field at "intr". In the peripheral: 0x11 edge/level, 0x12 rising, 0x13 falling, 0x14 clear, 0x15 enable.
// Only the peripherals below are configured, nothing here outlasts a restart, and nothing is touched without the boot argument platform-sleep=1.
#include "Opd2515PmicIrq.h"
#include "Opd2515PmicIrqProto.h"
#ifndef OPD2515_PMIC_IRQ_HOST_TEST
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" {
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
int armcpu_spi_mask(uint32_t intid, bool masked);
uint64_t armcpu_spi_count(uint32_t intid);
int opd2515_fastchg_plug_watch(int on);
}

using namespace opd2515_pmic_irq;

namespace {

constexpr uint64_t kChnMap = 0x0c403000ULL, kOwner = 0x0c42a000ULL, kObs = 0x0c4c0000ULL, kChn = 0x0c900000ULL;
constexpr uint64_t kPending = 0x0c8c0000ULL;
constexpr uint32_t kAccEnable = 0x100u, kIrqStatus = 0x104u, kIrqClear = 0x108u;
constexpr uint8_t  kRtSts = 0x10, kSetType = 0x11, kPolHigh = 0x12, kPolLow = 0x13, kLatchedClr = 0x14, kEnSet = 0x15;
constexpr uint32_t kPdcVersion = 0x1000u, kPdcCfg1 = 0x114u, kPdcBank0 = 0x10u;

// bit: what the source is about; edges: every bit that raises an interrupt, on the falling edge if low
struct Source { const char *name; uint32_t ppid; uint8_t bit, edges; bool low; int32_t apid; uint32_t owner; volatile uint8_t *obs, *chn; int32_t rc; volatile uint32_t hits; };
Source gKey = {"power key", 0x013u, 0x80u, 0xc0u, false, -1, 0u, nullptr, nullptr, 1, 0u};
Source gVol = {"volume down", 0u, 0x01u, 0x01u, true, -1, 0u, nullptr, nullptr, 1, 0u};   // a PMIC GPIO, low while pressed
Source gAlarm = {"clock alarm", 0x062u, 0x02u, 0x02u, false, -1, 0u, nullptr, nullptr, 1, 0u};
Source gClock = {"clock", 0x061u, 0u, 0u, false, -1, 0u, nullptr, nullptr, 1, 0u};   // only read
// The battery gauge (QBG) in the charger PMIC, SID 7. It measures by itself, also while the chip sleeps, and keeps the average of its last
// bursts (Linux qti-qbg.c has an older version of it). Found by comparing with what SOCCP reports: voltage at 0xc0 with its current at 0xc4,
// voltage at 0xb0 with currents at 0xb4 and 0xb6; 0.19463 mV and roughly 0.98 mA (+-15 %) a step. Only read, SOCCP owns it.
Source gGauge = {"gauge", 0x74fu, 0u, 0u, false, -1, 0u, nullptr, nullptr, 1, 0u};
volatile uint8_t *gPendVa, *gPdcVa, *gChnAll, *gDist;
volatile uint32_t gArmed, gIrqs, gForeign, gForeignLast, gStorm;
volatile int32_t gAttachRc = 1;
Storm gRun;
void (*gKeyDown)(void);
uint32_t gPdcVer, gPdcCfgWas;

// Gunyah EL2 (ISV=1): plain non-writeback 32-bit accesses.
uint32_t rd(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}
void wr(volatile uint8_t *base, uint32_t off, uint32_t v) {
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(base + off) : "memory");
}
volatile uint8_t *map(uint64_t phys, uint64_t size, bool write) {   // kept for good
    const uint64_t page = phys & ~0xfffULL;
    IODeviceMemory *mem = IODeviceMemory::withRange(page, ((phys - page) + size + 0xfffULL) & ~0xfffULL);
    IOMemoryMap *m = mem ? mem->map(static_cast<IOOptionBits>(kIOMapAnywhere) | kIOMapInhibitCache | (write ? 0u : static_cast<IOOptionBits>(kIOMapReadOnly))) : nullptr;
    if (mem) mem->release();
    return m && m->getVirtualAddress() ? reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress()) + (phys - page) : nullptr;
}
int waitDone(volatile uint8_t *base) {
    for (uint32_t i = 0; i < 20000u; ++i) {
        const uint32_t st = rd(base, 0x08u);
        if (st & 1u) return st == 1u ? 0 : -3;
    }
    return -4;
}
int write8(volatile uint8_t *chn, uint8_t reg, uint8_t value) {
    if (!chn) return -1;
    wr(chn, 0x10u, value);
    wr(chn, 0x00u, cmdWrite(reg));
    return waitDone(chn);
}
int read8(volatile uint8_t *obs, uint8_t reg, uint8_t *value) {
    if (!obs) return -1;
    wr(obs, 0x00u, cmdRead(reg, 1u));
    const int rc = waitDone(obs);
    if (rc == 0) *value = static_cast<uint8_t>(rd(obs, 0x18u));
    return rc;
}

int readBytes(volatile uint8_t *obs, uint8_t reg, uint32_t n, uint8_t *out) {   // up to 8 at once
    if (!obs || n == 0u || n > 8u) return -1;
    wr(obs, 0x00u, cmdRead(reg, n));
    const int rc = waitDone(obs);
    if (rc != 0) return rc;
    const uint32_t v[2] = {rd(obs, 0x18u), n > 4u ? rd(obs, 0x1cu) : 0u};
    for (uint32_t i = 0; i < n; ++i) out[i] = static_cast<uint8_t>(v[i / 4u] >> (8u * (i % 4u)));
    return 0;
}

// The arbiter's rule: the interrupts of a peripheral go to the owner of the highest channel that is marked as interrupt owner.
void find(Source *const *list, uint32_t count) {
    // One scan during the one-time PMIC init. No permanent pointer slots needed.
    volatile uint8_t *m = map(kChnMap, 0x8000u, false);
    volatile uint8_t *o = map(kOwner, 0x8000u, false);
    if (!m || !o) return;
    for (uint32_t apid = 0; apid < kApids; ++apid) {
        const uint32_t v = rd(m, apid * 4u);
        for (uint32_t i = 0; i < count; ++i) {
            Source &s = *list[i];
            if (!channelServes(v, s.ppid, s.bit != 0u)) continue;
            s.apid = static_cast<int32_t>(apid);
            s.owner = rd(o, apid * 4u) & 7u;
        }
    }
}
void arm(Source &s) {
    if (s.apid < 0) { s.rc = -2; return; }
    if (s.owner != 0u) { s.rc = -13; return; }   // another processor's
    s.obs = map(kObs + kObsStride * static_cast<uint32_t>(s.apid), kObsStride, true);
    s.chn = map(kChn + kChnStride * static_cast<uint32_t>(s.apid), kChnStride, true);
    for (unsigned attempt = 0; attempt < 4u; ++attempt) {
        EdgeSetup was = {};
        int rc = read8(s.obs, kSetType, &was.type);
        if (!rc) rc = read8(s.obs, kPolHigh, &was.high);
        if (!rc) rc = read8(s.obs, kPolLow, &was.low);
        const uint8_t e = s.edges;
        const EdgeSetup set = edgeSetup(was, e, s.low);
        if (!rc) rc = write8(s.chn, kSetType, set.type);
        if (!rc) rc = write8(s.chn, kPolHigh, set.high);
        if (!rc) rc = write8(s.chn, kPolLow, set.low);
        if (!rc) rc = write8(s.chn, kLatchedClr, e);
        if (!rc) rc = write8(s.chn, kEnSet, e);
        s.rc = rc;
        if (!rc) { wr(s.chn, kIrqClear, e); wr(s.chn, kAccEnable, 1u); return; }
        IOSleep(25);
    }
}

uint32_t take(Source &s) {   // what fired, cleared
    if (s.rc != 0 || !s.chn) return 0u;
    const uint32_t st = rd(s.chn, kIrqStatus);
    if (st == 0u) return 0u;
    wr(s.chn, kIrqClear, st);
    (void)write8(s.chn, kLatchedClr, static_cast<uint8_t>(st));
    if (st & s.bit) s.hits = s.hits + 1u;
    return st;
}
void alarmOff() {
    if (gAlarm.rc != 0) return;
    (void)write8(gAlarm.chn, 0x46u, 0u);   // ALARM_CTRL1: off
    (void)write8(gAlarm.chn, 0x48u, 1u);   // ALARM_CTRL2: cleared
}
// Interrupts the boot loader left enabled for us and nobody serves: only the arbiter's status is cleared (Linux cleanup_irq).
void dropForeign() {
    for (uint32_t w = 0; w < kApids / 32u; ++w) {
        uint32_t pending = rd(gPendVa, 4u * w);
        while (pending) {
            const uint32_t apid = w * 32u + static_cast<uint32_t>(__builtin_ctz(pending));
            pending &= pending - 1u;
            if (static_cast<int32_t>(apid) == gKey.apid || static_cast<int32_t>(apid) == gVol.apid || static_cast<int32_t>(apid) == gAlarm.apid) continue;
            wr(gChnAll, kChnStride * apid + kIrqClear, 0xffu);
            gForeign = gForeign + 1u;
            gForeignLast = apid;
        }
    }
}
void onIrq(void *) {
    gIrqs = gIrqs + 1u;
    const uint32_t key = take(gKey) | take(gVol), alarm = take(gAlarm);
    if (alarm & gAlarm.bit) alarmOff();
    if (key && gKeyDown) gKeyDown();
    if (key == 0u && alarm == 0u) dropForeign();
    if (gRun.step(key != 0u || alarm != 0u)) {
        (void)armcpu_spi_mask(OPD_PMIC_INTID, true);
        gStorm = 1u;
        gArmed = 0u;
    }
}

void attachThread(void *, wait_result_t) {
    for (unsigned tries = 0; tries < 240u; ++tries) {   // the interrupt controller's driver may start later
        gAttachRc = armcpu_spi_attach(OPD_PMIC_INTID, false, onIrq, nullptr, nullptr, nullptr);
        if (gAttachRc != kIOReturnNotReady) break;
        IOSleep(250);
    }
    if (gAttachRc == 0 && gKey.rc == 0) gArmed = 1u;
    IOLog("OPD2515-PMIC: interrupts %s: line %d, power key apid %d rc %d, alarm apid %d (owner %u) rc %d, pdc 0x%x cfg 0x%x\n", gArmed ? "on" : "OFF", gAttachRc,
          gKey.apid, gKey.rc, gAlarm.apid, gAlarm.owner, gAlarm.rc, gPdcVer, gPdcCfgWas);
    thread_terminate(current_thread());
}

#endif // OPD2515_PMIC_IRQ_HOST_TEST

bool readProperty(IORegistryEntry *node, const char *name, void *out, unsigned size) {
    auto *data = node ? OSDynamicCast(OSData, node->getProperty(name)) : nullptr;
    if (!data || data->getLength() != size) return false;
    memcpy(out, data->getBytesNoCopy(), size);
    return true;
}

bool pdcCompatible(const char *bytes, unsigned length) {
    // ADT compatible holds a list of NUL-terminated names.
    unsigned start = 0;
    for (unsigned i = 0; i < length; ++i) {
        if (bytes[i]) continue;
        const unsigned size = i + 1 - start;
        if ((size == sizeof("qcom,alor-pdc") && !memcmp(bytes + start, "qcom,alor-pdc", size)) ||
            (size == sizeof("qcom,pdc") && !memcmp(bytes + start, "qcom,pdc", size))) return true;
        start = i + 1;
    }
    return false;
}

// Check the entire ADT region against /arm-io, then the requested span
// against that region. Subtract offsets only after checking their order.
constexpr bool includesRegister(const uint64_t *bus, const uint64_t *region, uint64_t addr, uint64_t size) {
    if (region[0] < bus[0] || addr < bus[1]) return false;
    const uint64_t offset = region[0] - bus[0], target = addr - bus[1];
    return offset <= bus[2] && region[1] <= bus[2] - offset && offset <= target &&
           target - offset <= region[1] && size <= region[1] - (target - offset);
}

// The PMIC uses the first PDC range. GPIO 55 also needs the SPI type
// word for SPI 506 (INTID 538) in the second range.
__attribute__((noinline)) volatile uint8_t *mapPdc(bool spiCfg) {
    constexpr uint64_t base = 0x0b220000u, bytes = 0x2000u, tapSpi = 0x1796012cu;
    auto *soc = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    auto *node = IORegistryEntry::fromPath("/arm-io/pdc", gIODTPlane);
    auto *ids = node ? OSDynamicCast(OSData, node->getProperty("compatible")) : nullptr;
    uint64_t bus[3], reg[4];
    const bool valid = readProperty(soc, "ranges", bus, sizeof(bus)) &&
        ids && pdcCompatible(static_cast<const char *>(ids->getBytesNoCopy()), ids->getLength()) &&
        (readProperty(node, "reg", reg, sizeof(reg)) ||
         (!spiCfg && readProperty(node, "reg", reg, 2 * sizeof(uint64_t)))) &&
        includesRegister(bus, reg, base, bytes) &&
        (!spiCfg || includesRegister(bus, reg + 2, tapSpi, sizeof(uint32_t)));
    if (node) node->release();
    if (soc) soc->release();
    if (!valid) return nullptr;
    return spiCfg ? map(tapSpi, sizeof(uint32_t), true) : map(base, bytes, true);
}

#ifndef OPD2515_PMIC_IRQ_HOST_TEST
// Use the same ADT translation as ArmCpu. Only the first GICD page is needed.
__attribute__((noinline)) volatile uint8_t *mapDistributor() {
    constexpr uint64_t base = 0x17000000u;
    auto *soc = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    auto *intc = IORegistryEntry::fromPath("/arm-io/intc", gIODTPlane);
    uint64_t bus[3], reg[4];
    char compatible[11];
    const bool valid = readProperty(soc, "ranges", bus, sizeof(bus)) &&
        readProperty(intc, "compatible", compatible, sizeof(compatible)) &&
        !memcmp(compatible, "arm,gic-v3", sizeof(compatible)) &&
        readProperty(intc, "reg", reg, sizeof(reg)) && reg[0] >= bus[0] &&
        bus[1] <= base && reg[0] - bus[0] == base - bus[1] &&
        includesRegister(bus, reg, base, 0x10000u);
    if (intc) intc->release();
    if (soc) soc->release();
    return valid ? map(base, 0x1000u, true) : nullptr;
}

#endif // OPD2515_PMIC_IRQ_HOST_TEST

// ---- Pins that end a sleep ----
// Linux pinctrl-alor.c maps some pins of the main chip to inputs of the wake controller. A pin's registers: +0 config, +4 level (bit 0),
// +8 interrupt (bit 6 wake line present, bit 7 on).
enum TapFrame : uint8_t { kTapIdle, kTapQueued, kTapReading, kTapReadingResume, kTapClosed = 0x80 };
struct WakePin {
    uint32_t gpio, pdcPin;
    PdcTrigger edge;
    volatile bool ready; // on also covers a partial arm or a failed restore
    bool spiLevelWas;
    uint8_t tapFrame;
    uint8_t diag;
    volatile uint8_t *va;
    volatile uint32_t on, hits;
    volatile int32_t rc;
    uint32_t pdcWas, intrWas, hitsAtArm;
};
static_assert(sizeof(WakePin) == 48, "keep the existing arm64 wake pin footprint");
static_assert(__builtin_offsetof(WakePin, diag) == 15, "use the byte before va");
// The Hall sensor of the cover (BU52053NVX, output low near the magnet): the tablet's own sensor registry has "dri_irq_num 88,
// irq_is_chip_pin 1". The audio processor reads it while awake. Both edges arrive, only an open cover wakes.
static_assert(pdcIntid(136u) == OPD_COVER_INTID && pdcIntid(139u) == OPD_PLUG_INTID && pdcIntid(182u) == OPD_TAP_INTID, "the pins and their interrupts");
WakePin gCover = {88u, 136u, kPdcBothEdges, false, false, kTapIdle, 0u, nullptr, 0u, 0u, 1, 0u, 0u, 0u};
// The charge pump, which pulls the line low for a moment when a charger is plugged in (Opd2515FastChg.cpp). In use only for a sleep.
WakePin gPlug = {61u, 139u, kPdcFalling, false, false, kTapIdle, 0u, nullptr, 0u, 0u, 1, 0u, 0u, 0u};
// The touch controller (GT9966), only while it waits for a tap (Opd2515TouchTap.h). It pulls the line low when it has one.
WakePin gTap = {55u, 182u, kPdcFalling, false, false, kTapIdle, 0u, nullptr, 0u, 0u, 1, 0u, 0u, 0u};
volatile uint8_t *gTapSpiCfg;
constexpr uint32_t kTapSpiBit = 1u << (OPD_TAP_INTID % 32u);
void (*volatile gTapFell)(void) = nullptr;

TapSnapshot tapSnapshot() {
    if (!opd2515_tap_should_wake()) return {-1, 0, 0, 0, 0, 0};
    constexpr uint32_t word = 4u * (OPD_TAP_INTID / 32u);
    constexpr uint32_t cfg = 0xc00u + 4u * (OPD_TAP_INTID / 16u);
    constexpr uint32_t shift = 2u * (OPD_TAP_INTID % 16u);
    return {opd2515_tap_level(), rd(gPdcVa, pdcConfigReg(gTap.pdcPin)),
            (rd(gTapSpiCfg, 0) & kTapSpiBit) ? 1u : 0u, (rd(gDist, cfg) >> shift) & 3u,
            (rd(gDist, 0x100u + word) & kTapSpiBit) ? 1u : 0u,
            (rd(gDist, 0x200u + word) & kTapSpiBit) ? 1u : 0u};
}

// A resume can arrive after the last GEST transfer, with INT already HIGH.
// Keep one recheck for the reader. If it publishes idle first, queue it here.
void queueTapFrame(bool resume = false) {
    if (!resume && !opd2515_tap_line_low()) return;
    uint8_t state = kTapIdle;
    for (;;) {
        const bool defer = resume && state == kTapReading;
        if (state != kTapIdle && !defer) return;
        const uint8_t next = defer ? kTapReadingResume : kTapQueued;
        if (!__atomic_compare_exchange_n(&gTap.tapFrame, &state, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        if (defer) return;
        break;
    }
    void (*const fell)(void) = __atomic_load_n(&gTapFell, __ATOMIC_ACQUIRE);
    if (fell) fell();
}

void onWakePin(void *pin) {
    WakePin *w = static_cast<WakePin *>(pin);
    __atomic_fetch_add(&w->hits, 1u, __ATOMIC_RELEASE);
#if defined(__aarch64__)
    // Complete the hit before ArmCpu deactivates the SPI via ICC_EOIR1_EL1.
    __asm__ volatile("dsb sy" ::: "memory");
#endif
    if (w == &gTap && __atomic_load_n(&w->ready, __ATOMIC_ACQUIRE)) queueTapFrame();
}

bool waitDistClear(uint32_t off, uint32_t mask) {
    for (unsigned n = 0; n < 10000; ++n)
        if (!(rd(gDist, off) & mask)) return true;
    return false;
}

struct WakePinIo {
    uint32_t id, cfg;
    volatile uint8_t *va;

    int attach(WakePin &w) { return armcpu_spi_attach(id, true, onWakePin, &w, nullptr, nullptr); }
    bool mask(bool masked) {
        if (armcpu_spi_mask(id, masked) != 0) return false;
        return !masked || waitDistClear(0, 1u << 31); // GICD_CTLR.RWP
    }
    bool inactive() { return waitDistClear(0x300u + 4u * (id / 32u), 1u << (id % 32u)); }
    uint32_t level() { return rd(va, 4u) & 1u; }
    uint32_t intr() { return rd(va, 8u); }
    void writeIntr(uint32_t value) { wr(va, 8u, value); }
    uint32_t pdc() { return rd(gPdcVa, cfg); }
    void writePdc(uint32_t value) { wr(gPdcVa, cfg, value); }
    bool isTap() const { return id == OPD_TAP_INTID; }
    bool spiLevel() { return (rd(gTapSpiCfg, 0) & kTapSpiBit) != 0; }
    bool setSpiLevel(bool level) {
        // 0xffffffff is a valid level-mode reset word. Only bit 26 is ours,
        // so restore from a fresh read even if other SPIs changed in sleep.
        const uint32_t cur = rd(gTapSpiCfg, 0);
        const uint32_t next = level ? cur | kTapSpiBit : cur & ~kTapSpiBit;
        if (next != cur) wr(gTapSpiCfg, 0, next);
        return spiLevel() == level;
    }
    void settle() { IODelay(20); }
    void recover(WakePin &w) { onWakePin(&w); }
    bool pending() { return rd(gDist, 0x200u + 4u * (id / 32u)) & (1u << (id % 32u)); }
    void clear() {
        wr(gDist, 0x280u + 4u * (id / 32u), 1u << (id % 32u));
        (void)pending(); // flush ICPENDR via ISPENDR
    }
};

int wakePinSet(WakePin &w, bool on) {
    const uint32_t id = pdcIntid(w.pdcPin);
    const uint32_t owned = wakePinOwnership(w);
    if (!on && !owned) return 0;   // also when platform sleep was never enabled
    if (!gDist || !gPdcVa || gPdcVer < kPdcEnableInConfig || gPdcVer == UINT32_MAX) return -1;
    if (&w == &gTap && !gTapSpiCfg) {
        gTapSpiCfg = mapPdc(true);
        if (!gTapSpiCfg) return -2;
    }
    if (!w.va) w.va = map(0x0f000000ULL + 0x100000ULL + w.gpio * 0x1000ULL, 0x10u, true);
    if (!w.va) return -2;
    WakePinIo io{id, pdcConfigReg(w.pdcPin), w.va};
    if (owned) {
        if (on && __atomic_load_n(&w.ready, __ATOMIC_ACQUIRE)) return 0;
        // Retry a previous failed rollback before taking fresh snapshots.
        if (disarmWakePin(w, io) != 0) return -3;
    }
    if (on && io.isTap()) {
        w.diag = 0;
        __atomic_store_n(&w.tapFrame, kTapIdle, __ATOMIC_RELEASE);
    }
    return on ? armWakePin(w, io) : 0;
}

#ifndef OPD2515_PMIC_IRQ_HOST_TEST
void wakePinShow(const char *name, const WakePin &w) {
    sm8845_usbcon_printf("\r\n[pirq] %s on=%u rc=%d edges=%u level=%u pin=0x%x intr=0x%x was 0x%x pdc=0x%x was 0x%x\r\n", name, wakePinOwnership(w), w.rc,
                         __atomic_load_n(&w.hits, __ATOMIC_ACQUIRE), w.va ? rd(w.va, 4u) & 1u : 9u,
                         w.va ? rd(w.va, 0u) : 0u, w.va ? rd(w.va, 8u) : 0u, w.intrWas, gPdcVa ? rd(gPdcVa, pdcConfigReg(w.pdcPin)) : 0u, w.pdcWas);
}
#endif // OPD2515_PMIC_IRQ_HOST_TEST

int plugSet(bool on) {
    if (!on) {
        if (wakePinOwnership(gPlug) == 1u)
            sm8845_usbcon_printf("[pmic] plug disarm hits=%u/%u lvl=%u pdc=0x%x\r\n",
                                 __atomic_load_n(&gPlug.hits, __ATOMIC_ACQUIRE), gPlug.hitsAtArm,
                                 rd(gPlug.va, 4u) & 1u, rd(gPdcVa, pdcConfigReg(gPlug.pdcPin)));
        const int rc = wakePinSet(gPlug, false);
        if (rc) sm8845_usbcon_printf("[pmic] plug disarm err=%d\r\n", rc);
        return opd2515_fastchg_plug_watch(0);
    }
    if (opd2515_fastchg_plug_watch(1) == 0) return 0;
    if (wakePinSet(gPlug, true) == 0) return 1;
    (void)opd2515_fastchg_plug_watch(0);
    return 0;
}

#ifndef OPD2515_PMIC_IRQ_HOST_TEST
int clockNow(uint32_t *seconds) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
        uint8_t b = 0;
        const int rc = read8(gClock.obs, static_cast<uint8_t>(0x48u + i), &b);
        if (rc != 0) return rc;
        v |= static_cast<uint32_t>(b) << (8u * i);
    }
    *seconds = v;
    return 0;
}

int cmdPirq(const char *line) {   // pirq | pirq batt | pirq pins | pirq alarm <seconds>
    if (!line || strncmp(line, "pirq", 4) != 0 || (line[4] != '\0' && line[4] != ' ')) return 0;
    if (strncmp(line, "pirq alarm ", 11) == 0)
        sm8845_usbcon_printf("\r\n[pirq] alarm rc=%d\r\n", opd2515_pmic_alarm(static_cast<uint32_t>(strtoul(line + 11, nullptr, 0))));
    if (strcmp(line, "pirq pins") == 0) {   // the cover, the charger and the touch controller, awake: the last sleep's setting, edges seen, level now
        wakePinShow("cover", gCover);
        wakePinShow("plug", gPlug);
        wakePinShow("touch", gTap);
        return 1;
    }
    if (strcmp(line, "pirq batt") == 0) {
        int32_t i[3] = {};
        uint32_t uv = 0;
        const int r = opd2515_pmic_battery(i, &uv);
        sm8845_usbcon_printf("\r\n[pirq] gauge apid=%d owner=%u rc=%d: out of the battery %d %d %d steps, %u uV\r\n", gGauge.apid, gGauge.owner, r, i[0], i[1], i[2], uv);
        return 1;
    }
    uint8_t rt = 0;
    const int rc = read8(gKey.obs, kRtSts, &rt);
    sm8845_usbcon_printf("\r\n[pirq] armed=%u line rc=%d storm=%u irqs=%u foreign=%u (last apid %u) pdc=0x%x cfg=0x%x was 0x%x\r\n", gArmed, gAttachRc, gStorm, gIrqs,
                         gForeign, gForeignLast, gPdcVer, gPdcVa ? rd(gPdcVa, kPdcCfg1) : 0u, gPdcCfgWas);
    const Source *const all[3] = {&gKey, &gVol, &gAlarm};
    for (const Source *s : all)
        sm8845_usbcon_printf("[pirq] %s: apid=%d owner=%u rc=%d hits=%u status=0x%x\r\n", s->name, s->apid, s->owner, s->rc, s->hits, s->rc == 0 ? rd(s->chn, kIrqStatus) : 0u);
    uint32_t t = 0;
    const int rcT = clockNow(&t);
    sm8845_usbcon_printf("[pirq] key level=0x%x rc=%d clock=%u rc=%d\r\n", rt, rc, t, rcT);
    return 1;
}

}  // namespace

extern "C" void opd2515_pmic_irq_init(uint32_t volDownPpid, void (*keyDown)(void)) {   // before anybody polls the key: the arbiter's observer channel has one user at a time
    static bool once = false;
    if (once) return;
    once = true;
    uint32_t wanted = 0u;
    if (!PE_parse_boot_argn("platform-sleep", &wanted, sizeof(wanted)) || wanted != 1u) return;   // the keys are polled as before
    gKeyDown = keyDown;
    gVol.ppid = volDownPpid & 0xfffu;
    Source *const list[5] = {&gKey, &gAlarm, &gClock, &gGauge, &gVol};
    find(list, gVol.ppid ? 5u : 4u);
    if (gGauge.apid >= 0) gGauge.obs = map(kObs + kObsStride * static_cast<uint32_t>(gGauge.apid), kObsStride, true);
    if (gClock.apid >= 0) gClock.obs = map(kObs + kObsStride * static_cast<uint32_t>(gClock.apid), kObsStride, true);
    gPendVa = map(kPending, 0x1000u, false);
    gPdcVa = mapPdc(false);
    gDist = mapDistributor();
    gChnAll = map(kChn, static_cast<uint64_t>(kChnStride) * kApids, true);
    sm8845_usbcon_register_cmd(cmdPirq);
    if (!gPendVa || !gPdcVa || !gChnAll) return;
    arm(gKey);
    arm(gAlarm);
    if (gVol.ppid) arm(gVol);
    gPdcVer = rd(gPdcVa, kPdcVersion);
    gPdcCfgWas = rd(gPdcVa, kPdcCfg1);
    if (gPdcVer >= kPdcEnableInConfig) {
        wr(gPdcVa, kPdcCfg1, pdcConfig(gPdcCfgWas, kPdcLevelHigh));
    } else {
        wr(gPdcVa, kPdcCfg1, kPdcLevelHigh);
        wr(gPdcVa, kPdcBank0, rd(gPdcVa, kPdcBank0) | (1u << 1));
    }
    thread_t th = nullptr;
    if (kernel_thread_start(attachThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
}

#endif // OPD2515_PMIC_IRQ_HOST_TEST

extern "C" int opd2515_cover_set(int on) { return wakePinSet(gCover, on != 0) == 0 && on ? 1 : 0; }

extern "C" int opd2515_cover_should_wake(void) {
    return __atomic_load_n(&gCover.ready, __ATOMIC_ACQUIRE) && coverOpenForWake(rd(gCover.va, 4u)) ? OpdPmicCover : OpdPmicNone;
}

// The level alone, for the clock that goes on in a sleep; the pin is set up for nothing. Mapped while the system runs, read by the last core.
extern "C" int opd2515_cover_closed(int mayMap) {
    if (!gCover.va && mayMap != 0) gCover.va = map(0x0f000000ULL + 0x100000ULL + gCover.gpio * 0x1000ULL, 0x10u, true);
    return gCover.va && (rd(gCover.va, 4u) & 1u) == 0u ? 1 : 0;
}

extern "C" int opd2515_plug_wake_set(int on) { return plugSet(on != 0); }

extern "C" int opd2515_plug_should_wake(void) { return __atomic_load_n(&gPlug.ready, __ATOMIC_ACQUIRE) ? OpdPmicPlug : OpdPmicNone; }

extern "C" int opd2515_plug_or_cover_pending(void) {
    // The pump holds the line low until its flags are read. An open cover
    // alone is normal, so require an edge since the cover was armed.
    if (opd2515_plug_should_wake() &&
        (__atomic_load_n(&gPlug.hits, __ATOMIC_ACQUIRE) != gPlug.hitsAtArm || !(rd(gPlug.va, 4u) & 1u)))
        return OpdPmicPlug;
    if (opd2515_cover_should_wake() && __atomic_load_n(&gCover.hits, __ATOMIC_ACQUIRE) != gCover.hitsAtArm)
        return OpdPmicCover;
    return OpdPmicNone;
}

extern "C" int opd2515_tap_set(int on, void (*fell)(void)) {
    // Capture the armed settings before disarm masks the SPI and restores PDC.
    TapSnapshot snap = {};
    if (!on) {
        snap = tapSnapshot();
        // Close admission and retain the last accepted pulse in one RMW.
        // Even a producer already past ready cannot CAS a closed frame.
        __atomic_fetch_or(&gTap.tapFrame, kTapClosed, __ATOMIC_ACQ_REL);
    }
    __atomic_store_n(&gTapFell, on ? fell : nullptr, __ATOMIC_RELEASE);
    // gTap.rc tracks SPI attachment across retries, independently of this operation.
    const int rc = wakePinSet(gTap, on != 0);
    const uint32_t owned = wakePinOwnership(gTap);
    if (on) snap = tapSnapshot();
    sm8845_usbcon_printf("[pmic] tap %s rc=%d on=%u ready=%u hits=%u/%u lvl=%d spi=%llu pdc=0x%x scfg=%u icfg=%u en=%u pend=%u diag=0x%02x\r\n",
                         on ? "arm" : "disarm", rc, owned, __atomic_load_n(&gTap.ready, __ATOMIC_ACQUIRE) ? 1u : 0u,
                         __atomic_load_n(&gTap.hits, __ATOMIC_ACQUIRE), gTap.hitsAtArm, snap.level, armcpu_spi_count(OPD_TAP_INTID),
                         snap.pdc, snap.spiLevel, snap.icfg, snap.enabled, snap.pending, gTap.diag);
    if (!on) return rc;
    if (rc == 0) return 1;
    __atomic_store_n(&gTapFell, nullptr, __ATOMIC_RELEASE);
    // A failed rollback keeps the original snapshots and ownership in on.
    return owned ? rc : 0;
}

extern "C" int opd2515_tap_cleanup_pending(void) {
    return wakePinOwnership(gTap) != 0u && !__atomic_load_n(&gTap.ready, __ATOMIC_ACQUIRE);
}

extern "C" int opd2515_tap_level(void) {
    if (!gTap.va) return -1;
    const uint32_t input = rd(gTap.va, 4u);
    return input == UINT32_MAX ? -1 : static_cast<int>(input & 1u);
}

extern "C" int opd2515_tap_line_low(void) { return opd2515_tap_level() == 0; }

extern "C" void opd2515_tap_sleep_snapshot(int after) {
    if (opd2515_tap_should_wake()) gTap.diag |= tapSnapshot().flags(after != 0);
}

extern "C" void opd2515_tap_resume_pulse(void) {
    if (opd2515_tap_should_wake()) queueTapFrame(true);
}

extern "C" void opd2515_tap_read_begin(void) {
    __atomic_store_n(&gTap.tapFrame, kTapReading, __ATOMIC_RELEASE);
}

extern "C" int opd2515_tap_read_pending(void) {
    // Closing the route stops producers, but the reader still owns the frame.
    const auto state = __atomic_load_n(&gTap.tapFrame, __ATOMIC_ACQUIRE) & ~kTapClosed;
    return state == kTapReading || state == kTapReadingResume;
}

extern "C" int opd2515_tap_take_resume(void) {
    uint8_t expected = kTapClosed | kTapReadingResume;
    return __atomic_compare_exchange_n(&gTap.tapFrame, &expected, kTapClosed | kTapReading, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

extern "C" void opd2515_tap_finish_recheck(void) {
    __atomic_store_n(&gTap.tapFrame, kTapClosed, __ATOMIC_RELEASE);
}

extern "C" void opd2515_tap_read_end(void) {
    // Publish idle before sampling. A low line may have no new falling edge.
    const uint8_t previous = __atomic_exchange_n(&gTap.tapFrame, kTapIdle, __ATOMIC_ACQ_REL);
    if (opd2515_tap_should_wake()) queueTapFrame(previous == kTapReadingResume);
}

extern "C" int opd2515_tap_should_wake(void) { return __atomic_load_n(&gTap.ready, __ATOMIC_ACQUIRE) ? OpdPmicTap : OpdPmicNone; }

#ifndef OPD2515_PMIC_IRQ_HOST_TEST
extern "C" int opd2515_pmic_irq_armed(void) { return gArmed ? 1 : 0; }

extern "C" int opd2515_pmic_keys_armed(void) { return gArmed && gVol.rc == 0 ? 1 : 0; }

extern "C" int opd2515_pmic_irq_should_wake(void) {
    if (!gArmed) return OpdPmicNone;
    if (rd(gKey.chn, kIrqStatus) & gKey.bit) return OpdPmicPowerKey;   // it stays latched, the handler takes it after the wake
    (void)take(gKey);   // volume keys do not end a sleep
    (void)take(gVol);
    if (take(gAlarm) & gAlarm.bit) { alarmOff(); return OpdPmicAlarm; }
    dropForeign();
    return OpdPmicNone;
}

extern "C" int opd2515_pmic_battery(int32_t raw[3], uint32_t *microvolts) {
    uint8_t b[6] = {}, c[4] = {};
    int rc = gGauge.apid >= 0 ? readBytes(gGauge.obs, 0xc0u, 6u, b) : -2;
    if (rc == 0) rc = readBytes(gGauge.obs, 0xb4u, 4u, c);
    if (rc != 0) return rc;
    *microvolts = static_cast<uint32_t>((static_cast<uint64_t>(b[0] | (b[1] << 8)) * 19463u) / 100u);
    raw[0] = static_cast<int16_t>(b[4] | (b[5] << 8));
    raw[1] = static_cast<int16_t>(c[0] | (c[1] << 8));
    raw[2] = static_cast<int16_t>(c[2] | (c[3] << 8));
    return 0;
}

extern "C" int opd2515_pmic_alarm(uint32_t seconds) {
    if (gAlarm.rc != 0) return gAlarm.rc;
    alarmOff();
    if (seconds == 0u) return 0;
    uint32_t now = 0;
    int rc = clockNow(&now);
    const AlarmBytes at = alarmAt(now, seconds);
    for (uint32_t i = 0; i < 4u && rc == 0; ++i) rc = write8(gAlarm.chn, static_cast<uint8_t>(0x40u + i), at.b[i]);
    if (rc == 0) rc = write8(gAlarm.chn, 0x46u, 0x80u);
    return rc;
}
#endif // OPD2515_PMIC_IRQ_HOST_TEST
