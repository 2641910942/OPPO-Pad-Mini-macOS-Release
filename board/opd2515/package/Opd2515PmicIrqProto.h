// SPDX-License-Identifier: BSD-2-Clause-Patent
// Words and rules of the PMIC interrupts (Opd2515PmicIrq.cpp), without any kernel dependency: tests/pmic_irq_host_test.cpp checks them
// against Linux spmi-pmic-arb.c (v8), qcom-pdc.c (v3.2) and rtc-pm8xxx.c (PMK8350 layout).
#pragma once
#include <stdint.h>

namespace opd2515_pmic_irq {

constexpr uint32_t kApids = 2048u, kObsStride = 0x20u, kChnStride = 0x200u;

// Commands of the arbiter: EXT_WRITEL is 0, EXT_READL is 1; the register's low byte in bits 11:4, bytes - 1 in bits 2:0.
constexpr uint32_t cmdRead(uint8_t reg, uint32_t bytes) { return (1u << 27) | (static_cast<uint32_t>(reg) << 4) | ((bytes - 1u) & 7u); }
constexpr uint32_t cmdWrite(uint8_t reg) { return static_cast<uint32_t>(reg) << 4; }

// A channel map word: the peripheral (SID << 8 | peripheral) in bits 11:0, "owns the interrupt" in bit 31. The channels are looked at in rising
// order and the last match counts.
constexpr bool channelServes(uint32_t word, uint32_t ppid, bool forInterrupt) {
    return word != 0u && word != 0xffffffffu && (word & 0xfffu) == ppid && (!forInterrupt || (word >> 31) != 0u);
}

// The three set-up registers of a peripheral's interrupts (0x11 edge, 0x12 rising, 0x13 falling) with the bits of `edges` on one edge only; the
// other bits stay as they are.
struct EdgeSetup { uint8_t type, high, low; };
constexpr EdgeSetup edgeSetup(EdgeSetup was, uint8_t edges, bool falling) {
    const uint8_t off = static_cast<uint8_t>(~edges);
    return {static_cast<uint8_t>(was.type | edges),
            static_cast<uint8_t>(falling ? was.high & off : was.high | edges),
            static_cast<uint8_t>(falling ? was.low | edges : was.low & off)};
}

// The wake controller's word for a pin: the trigger in bits 2:0, from version 3.2 on the enable in bit 3.
enum PdcTrigger : uint32_t { kPdcFalling = 2u, kPdcLevelHigh = 4u, kPdcBothEdges = 7u };
constexpr uint32_t kPdcEnableInConfig = 0x30200u;   // version with bit 3 in use
constexpr uint32_t pdcConfig(uint32_t was, PdcTrigger trigger) { return (was & ~0xfu) | (1u << 3) | trigger; }

constexpr bool wakeEdgeSeen(PdcTrigger edge, uint32_t before, uint32_t after) {
    return before != after && (edge == kPdcBothEdges || (edge == kPdcFalling && after == 0u));
}

constexpr bool coverOpenForWake(uint32_t input) {
    return input != UINT32_MAX && (input & 1u) != 0u;
}

// The word of a pin, and the interrupt it raises: the live device tree's qcom,pdc-ranges has 0 -> SPI 745, 130 -> SPI 717 and 180 -> SPI 504 for the pins
// used here.
constexpr uint32_t pdcConfigReg(uint32_t pin) { return 0x110u + 4u * pin; }
constexpr uint32_t pdcIntid(uint32_t pin) { return 32u + (pin < 130u ? 745u + pin : pin < 180u ? 717u + pin - 130u : 504u + pin - 180u); }

// Stick until disarm. Bits 0/1 and 6/7 distinguish entry from return.
// Bits 2..5 flag departures from the armed routing at either checkpoint.
struct TapSnapshot {
    int level;
    uint32_t pdc, spiLevel, icfg, enabled, pending;

    uint8_t flags(bool after) const {
        uint8_t bits = 0;
        if (level == 0) bits |= after ? 0x02u : 0x01u;
        if ((pdc & 15u) != pdcConfig(0, kPdcFalling)) bits |= 0x04u;
        if (spiLevel) bits |= 0x08u;
        if (icfg != 2u) bits |= 0x10u;
        if (!enabled) bits |= 0x20u;
        if (pending) bits |= after ? 0x80u : 0x40u;
        return bits;
    }
};

// Plug and cover share a GIC word. Each wake pin owns only its pending bit
// after attach, and only the wake-enable bit of its TLMM interrupt word.
template<class Pin, class Io>
bool restoreWakeIntr(const Pin &w, Io &io) {
    const uint32_t cur = io.intr();
    if (cur == 0xffffffffu) return false;
    if ((cur & 128u) == (w.intrWas & 128u)) return true;
    io.writeIntr((cur & ~128u) | (w.intrWas & 128u));
    const uint32_t intrNow = io.intr();
    return intrNow != 0xffffffffu && (intrNow & 128u) == (w.intrWas & 128u);
}

// The last core can see ownership even after the interrupt callback has
// been disabled. Only a completed restore publishes zero again.
template<class Pin>
uint32_t wakePinOwnership(const Pin &w) {
    return __atomic_load_n(&w.on, __ATOMIC_ACQUIRE);
}

template<class Pin, class Io>
int disarmWakePin(Pin &w, Io &io) {
    __atomic_store_n(&w.ready, false, __ATOMIC_RELEASE);
    if (!io.mask(true) || !io.inactive()) return -3;
    if (wakePinOwnership(w) == 2u) { // attached, but neither PDC nor TLMM was touched
        io.clear();
        __atomic_store_n(&w.on, 0u, __ATOMIC_RELEASE);
        return 0;
    }

    // A failed initial PDC read can leave only TLMM to restore.
    bool pdcOk = true;
    if (w.pdcWas != 0xffffffffu) {
        io.writePdc(w.pdcWas);
        const uint32_t pdcNow = io.pdc();
        pdcOk = pdcNow != 0xffffffffu && (pdcNow & 0xfu) == (w.pdcWas & 0xfu);
        if (io.isTap() && !io.setSpiLevel(w.spiLevelWas)) pdcOk = false;
    }
    const bool intrOk = restoreWakeIntr(w, io);
    io.clear(); // restoring the trigger can itself create an edge
    if (!pdcOk || !intrOk) return -3;
    __atomic_store_n(&w.on, 0u, __ATOMIC_RELEASE);
    return 0;
}

template<class Pin, class Io>
int armWakePin(Pin &w, Io &io) {
    // Attach enables the SPI. Drain a boot-time ISR on any CPU before
    // changing the trigger. ArmCpu runs the handler before EOI.
    __atomic_store_n(&w.on, 2u, __ATOMIC_RELEASE); // reserve the SPI before attach
    if (w.rc != 0) w.rc = io.attach(w);
    if (w.rc != 0) {
        __atomic_store_n(&w.on, 0u, __ATOMIC_RELEASE);
        return -3;
    }
    if (!io.mask(true) || !io.inactive()) return -3;

    w.intrWas = io.intr();
    if (w.intrWas == 0xffffffffu) {
        io.clear();
        __atomic_store_n(&w.on, 0u, __ATOMIC_RELEASE);
        return -2;
    }
    const bool enable = (w.intrWas & (64u | 128u)) == 64u;
    const uint32_t armedIntr = enable ? w.intrWas | 128u : w.intrWas;
    if (enable) io.writeIntr(armedIntr);
    w.pdcWas = io.pdc();
    if (w.pdcWas == 0xffffffffu) {
        const bool restored = !enable || restoreWakeIntr(w, io);
        io.clear();
        __atomic_store_n(&w.on, restored ? 0u : 1u, __ATOMIC_RELEASE);
        return -2;
    }

    // Keep the output disabled during type change. Either transition can
    // latch a phantom on the masked SPI, including a delayed enable edge.
    if (io.isTap()) w.spiLevelWas = io.spiLevel();
    __atomic_store_n(&w.on, 1u, __ATOMIC_RELEASE); // retain snapshots until rollback succeeds
    io.writePdc((w.pdcWas & ~0xfu) | w.edge);
    const uint32_t cfg0 = io.pdc();
    if (cfg0 == 0xffffffffu || (cfg0 & 0xfu) != w.edge || (io.isTap() && !io.setSpiLevel(false))) {
        (void)disarmWakePin(w, io);
        return -3;
    }
    io.clear();
    const uint32_t lvlBefore = io.level();
    io.writePdc(pdcConfig(w.pdcWas, w.edge));
    const uint32_t cfg = io.pdc();
    const uint32_t intr = io.intr();
    if (cfg != 0xffffffffu && (cfg & 0xfu) == pdcConfig(0, w.edge) &&
        intr != 0xffffffffu && (intr & 128u) == (armedIntr & 128u)) {
        io.settle();
        w.hitsAtArm = __atomic_load_n(&w.hits, __ATOMIC_ACQUIRE);
        // GEST holds GPIO 55 low for a frame even if it arrived before
        // our first sample or before enable. Keep any latched IRQ for unmask.
        const uint32_t lvlAfter = io.level();
        bool check = io.isTap() && lvlAfter == 0u;
        if (!check && !wakeEdgeSeen(w.edge, lvlBefore, lvlAfter)) {
            io.clear();
            // ICPENDR may have erased a real edge after the last sample.
            check = wakeEdgeSeen(w.edge, lvlAfter, io.level());
        }
        const bool recover = check && !io.pending();
        // Unmask may dispatch immediately. Ignore earlier, stale attach IRQs.
        __atomic_store_n(&w.ready, true, __ATOMIC_RELEASE);
        if (io.mask(false)) {
            if (recover && __atomic_load_n(&w.hits, __ATOMIC_ACQUIRE) == w.hitsAtArm) io.recover(w);
            return 0;
        }
    }
    (void)disarmWakePin(w, io);
    return -3;
}

// A line that nobody can clear would keep a core busy for good: after so many interrupts in a row without a source of ours it is masked.
constexpr uint32_t kStormLimit = 1000u;
struct Storm {
    uint32_t idle = 0u;
    bool step(bool ours) {   // true: mask the line
        idle = ours ? 0u : idle + 1u;
        return idle >= kStormLimit;
    }
};

// The clock alarm compares 32-bit seconds, lowest byte first at 0x40; the clock itself wraps like any 32-bit counter.
struct AlarmBytes { uint8_t b[4]; };
constexpr AlarmBytes alarmAt(uint32_t now, uint32_t seconds) {
    const uint32_t at = now + seconds;
    return {{static_cast<uint8_t>(at), static_cast<uint8_t>(at >> 8), static_cast<uint8_t>(at >> 16), static_cast<uint8_t>(at >> 24)}};
}

} // namespace opd2515_pmic_irq
