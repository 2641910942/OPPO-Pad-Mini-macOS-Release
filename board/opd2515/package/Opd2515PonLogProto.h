// SPDX-License-Identifier: BSD-2-Clause-Patent
// Why the tablet went off and on again: the log that the PMK8550 keeps by itself in two of its memory blocks, over every restart.
//
// It tells a power key held down, an empty battery, too much current or heat and the chip's own watchdog from each other. It does not tell a restart that
// somebody asked for from a hang that the hypervisor's watchdog ended: both let the power hold go, and the entries are the same (seen on the tablet).
// Only reading; the chip's own sequencer writes.
//
// The format is the one of OPPO's public kernel source, drivers/soc/qcom/pmic-pon-log.c (android_kernel_oppo_sm8845, branch
// oppo/sm8845_b_16.0_pad_mini); the blocks are the ones its device tree names for this tablet: pmic-pon-log { nvmem = <sdam@7400, sdam@7500> }.
// Written anew, no line is taken over.
#pragma once
#include <stdint.h>

namespace opd2515_ponlog {

constexpr uint32_t kBlocks = 2u;
constexpr uint32_t kPpid[kBlocks] = {0x074u, 0x075u};
// In the first block: how many blocks there are (less one), where the next byte goes and in which block.
constexpr uint8_t kRegBlocks = 0x45u, kRegPush = 0x46u, kRegPushBlock = 0x47u;
// The ring: these bytes of the first block, then those of the second. An entry may begin in one and end in the other.
constexpr uint8_t kRegFirst = 0x4bu, kRegLast = 0xbfu;
constexpr uint32_t kPerBlock = static_cast<uint32_t>(kRegLast) - kRegFirst + 1u, kRing = kBlocks * kPerBlock;
constexpr uint32_t kMaxEntries = kRing / 4u;

enum Event : uint8_t {
    kStartTrigger = 0x01, kResetTrigger = 0x06, kResetType = 0x07, kWarmResets = 0x08, kFault12 = 0x09, kFault3 = 0x0a, kFaultPc = 0x0b,
    kFundamental = 0x0c, kStartBegins = 0x0d, kStarted = 0x0e, kWaitsForHold = 0x0f, kOtherFirst = 0x10, kOtherLast = 0x8e,
};

struct Entry { uint8_t state, event; uint16_t data; };

// What the chip's sequencer was doing when it wrote an entry.
inline const char *stateName(uint8_t state) {
    static constexpr const char *kNames[8] = {"fault", "going on", "going off", "on", "reset", "off", "fault", "warm reset"};
    return state < 8u ? kNames[state] : "?";
}

// The entries, oldest first. blocks/push/pushBlock: the three registers. -1 = that is no log.
inline int read(const uint8_t ring[kRing], uint8_t blocks, uint8_t push, uint8_t pushBlock, Entry out[kMaxEntries]) {
    if (blocks != kBlocks - 1u || push < kRegFirst || push > kRegLast || pushBlock >= kBlocks) return -1;
    const uint32_t end = pushBlock * kPerBlock + push - kRegFirst;
    uint32_t at = (end + kRing - 4u * kMaxEntries) % kRing;
    int n = 0;
    for (uint32_t i = 0u; i < kMaxEntries; ++i, at += 4u) {
        uint8_t b[4];
        for (uint32_t k = 0u; k < 4u; ++k) b[k] = ring[(at + k) % kRing];
        if ((b[0] | b[1] | b[2] | b[3]) == 0u) continue;   // never written
        out[n++] = Entry{b[0], b[1], static_cast<uint16_t>(b[2] << 8 | b[3])};
    }
    return n;
}

// The entries that belong to the last way down and up: after the start before the last one, up to the last one. False = no finished start in there.
// A warm reset is no way down: the chip counts how many there were since the last real one, and that many starts more belong to it, with what came before
// them. Otherwise a dip of the battery with a warm reset behind it would not be told.
inline bool lastTurn(const Entry *e, int n, int *from, int *to) {
    int last = -1, before = -1;
    uint32_t warm = 0u;
    for (int i = n - 1; i >= 0; --i) {
        if (last >= 0 && e[i].event == kWarmResets) warm = e[i].data;
        if (e[i].event != kStarted) continue;
        if (last < 0) last = i;
        else if (warm != 0u) --warm;
        else { before = i; break; }
    }
    *from = before + 1;
    *to = last;
    return last >= 0;
}

// Does it say something about the reason? Faults that are all zero do not.
inline bool tells(const Entry &e) {
    switch (e.event) {
    case kStartTrigger: case kResetTrigger: case kResetType: return true;
    case kFault12: case kFundamental: return e.data != 0u;
    case kFault3: return (e.data & 0xffu) != 0u;
    default: return e.event >= kOtherFirst && e.event <= kOtherLast && e.data != 0u;
    }
}

struct Text {
    char *p, *end, *begin;
    void add(const char *s) {
        while (*s != '\0' && p + 1 < end) *p++ = *s++;
        *p = '\0';
        if (*s != '\0') for (char *q = p; q > begin && p - q < 3; ) *--q = '.';   // cut
    }
    void hex(uint32_t v, uint32_t digits) {
        char s[9] = {};
        for (uint32_t i = 0u; i < digits && i < 8u; ++i) s[i] = "0123456789abcdef"[v >> (4u * (digits - 1u - i)) & 0xfu];
        add("0x"); add(s);
    }
    void bits(uint32_t v, const char *const names[8]) {
        bool more = false;
        for (uint32_t i = 0u; i < 8u; ++i) {
            if ((v >> i & 1u) == 0u) continue;
            if (more) add("+");
            more = true;
            if (names[i]) add(names[i]); else { add("bit "); hex(i, 1u); }
        }
    }
};

struct Named { uint16_t code; const char *name; };
template <uint32_t N> inline const char *nameOf(const Named (&t)[N], uint16_t code) {
    for (const Named &x : t) if (x.code == code) return x.name;
    return nullptr;
}

// Who asked: an interrupt line of one of the power chips. Chip, block and line where the number is not in the table.
inline void who(Text &t, const char *name, uint16_t code) {
    if (name) { t.add(name); return; }
    t.add("chip "); t.hex((code >> 3 & 1u) << 4 | code >> 12, 2u);
    t.add(" block "); t.hex(code >> 4 & 0xffu, 2u);
    t.add(" line "); t.hex(code & 7u, 1u);
}

// One entry in words. size: room in out, with the end mark.
inline void say(const Entry &e, char *out, uint32_t size) {
    static constexpr Named kStarts[] = {
        {0x0084, "power hold"}, {0x0085, "restart"}, {0x0086, "volume key"}, {0x0087, "power key"}, {0x0202, "charger"}, {0x0621, "clock alarm"},
        {0x0640, "sudden power loss"}, {0x18a0, "charger"}, {0x18c0, "GPIO 5 (chip 1)"}, {0x2763, "charger"}, {0x31c2, "charger"}, {0x71c2, "charger"}, {0x8732, "charger"},
    };
    static constexpr Named kResets[] = {
        {0x0080, "power key held"}, {0x0081, "volume key held"}, {0x0082, "power and volume key held"}, {0x0083, "watchdog of the power chip"},
        {0x0084, "power hold let go (a restart or power-off that was asked for, or a hang: the chip cannot tell)"}, {0x0085, "software reset"}, {0x0086, "volume key"},
        {0x0087, "power key"}, {0x21e3, "battery current alarm (chip 2)"}, {0x31f5, "battery current alarm (chip 3)"}, {0x11d0, "overcurrent (chip 1)"},
        {0x21d0, "overcurrent (chip 2)"}, {0x41d0, "overcurrent (chip 4)"}, {0x51d0, "overcurrent (chip 5)"},
    };
    static constexpr const char *kFault1[8] = {"GP0", "GP1", "GP2", "GP3", "bandgap", "overvoltage", "undervoltage", "analog supply"};
    static constexpr const char *kFault2[8] = {nullptr, nullptr, "power chip not ready", "FAULT_N", "watchdog", "sequence refused", "start repeated", "too hot"};
    static constexpr const char *kFault3Names[8] = {"GP4", "GP5", "GP6", "GP7", "GP8", "GP9", "GP10", "GP11"};
    static constexpr const char *kS3[8] = {nullptr, nullptr, nullptr, nullptr, "FAULT_N", "watchdog", "sequence refused", "keys held"};
    static constexpr const char *kPbl[8] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "XVDD", "DVDD"};
    if (size == 0u) return;
    Text t = {out, out + size, out};
    *out = '\0';
    const uint8_t low = static_cast<uint8_t>(e.data), high = static_cast<uint8_t>(e.data >> 8);
    const auto faults = [&] {
        if (e.data == 0u) t.add("none");
        t.bits(low, kFault1);
        if (low != 0u && high != 0u) t.add(", ");
        t.bits(high, kFault2);
    };
    switch (e.event) {
    case kStartTrigger: t.add("start by "); who(t, nameOf(kStarts, e.data), e.data); break;
    case kResetTrigger: t.add("off by "); who(t, nameOf(kResets, e.data), e.data); break;
    case kResetType:
        t.add(low == 1u ? "warm reset" : low == 4u ? "power off" : low == 7u ? "hard reset" : "reset of kind ");
        if (low != 1u && low != 4u && low != 7u) t.hex(low, 2u);
        break;
    case kWarmResets: t.add("warm resets "); t.hex(e.data, 4u); break;
    case kFault12: t.add("faults "); faults(); break;
    case kFault3: t.add("faults "); if (low != 0u) t.bits(low, kFault3Names); else t.add("none"); break;
    case kFaultPc: t.add("sequencer stood at "); t.hex(e.data, 4u); break;
    case kFundamental:
        t.add("full reset ");
        if (e.data == 0u) t.add("without a reason");
        t.bits(low, kS3);
        if (low != 0u && high != 0u) t.add(", ");
        t.bits(high, kPbl);
        break;
    case kStartBegins: t.add("start begins"); break;
    case kStarted: t.add("started"); break;
    case kWaitsForHold: t.add("waits for power hold"); break;
    default:
        if (e.event >= kOtherFirst && e.event <= kOtherLast) {
            t.add("chip "); t.hex((e.event - 0x0fu) % 32u, 2u); t.add(" bus "); t.hex((e.event - 0x0fu) / 32u, 1u); t.add(" faults "); faults();
        } else {
            t.add("event "); t.hex(e.event, 2u); t.add(" "); t.hex(e.data, 4u);
        }
        break;
    }
}

}  // namespace opd2515_ponlog
