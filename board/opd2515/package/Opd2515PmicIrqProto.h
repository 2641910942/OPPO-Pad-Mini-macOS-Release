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

// The word of a pin, and the interrupt it raises: the live device tree's qcom,pdc-ranges has 0 -> SPI 745, 130 -> SPI 717 and 180 -> SPI 504 for the pins
// used here.
constexpr uint32_t pdcConfigReg(uint32_t pin) { return 0x110u + 4u * pin; }
constexpr uint32_t pdcIntid(uint32_t pin) { return 32u + (pin < 130u ? 745u + pin : pin < 180u ? 717u + pin - 130u : 504u + pin - 180u); }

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
