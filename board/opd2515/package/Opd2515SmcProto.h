// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): the two keys of Apple's SMC that macOS needs. Everything else says "no such key".
//
// 'MSHP', read only: System Settings shows the three energy modes (Automatic, Low Power, High Power) only when IOKit's smcSupportsHPM() is
// true: a service of class AppleSMC whose user client answers this key with the byte 1. How macOS asks was worked out by the UniXNU port for
// the Xiaomi Pad 8 Pro (lenzhang/UniXNU-xiaomipad8pro, docs/policy.md section 12, BSD-2-Clause-Patent); this is a new, smaller implementation.
//
// 'CHLS', two bytes: the charge limit of System Settings > Battery. Byte 0 is the percentage, 0 = none; byte 1 has flags.
//  - Linux' driver for Apple's SMC (drivers/power/supply/macsmc-power.c) reads it on real Macs: a u16 with the percentage in the low byte; it
//    names 0x100 "force discharge" and does not use it. Bit 24 of the reason for not charging, CHNC, is this limit, the bit our battery publishes.
//  - PowerUI in macOS 27.3 takes 80 to 100 % from System Settings (-[PowerUISmartChargeManager client:setMCLLimit:withHandler:]) and hands it
//    to powerd (IOPSLimitBatteryLevel).
//  - That powerd then asks for the key's size (command 9), writes it (6) and clears it with two zeros, and that bits 1 and 2 of the flags mean
//    "do not charge to full" and "end of charge", is from the port for the OnePlus Pad 2 Pro (yzddmr6/onepluspad-2pro-macos, change 304). powerd is
//    not in the shared cache, so we have not seen it ourselves.
// The flags are kept and given back, nothing here acts on them: this tablet stops charging at the limit, it does not discharge down to it.
//
// Two libraries of macOS open the client. IOKit.framework uses connection type 1. libSMC (_SMCOpenAppleSMC) uses type 0 and says "failed" when
// that is refused or when selector 0 is. Type 0 is open to holders of the right to set the limit, and of Apple's right to read keys:
//  - whoever sets the limit must get in whichever library he uses;
//  - PerfPowerServices, which has the right too (yzddmr6, change 325), asks libSMC for all keys until the answer is "end of the list" (0xb8). With
//    no connection that never comes and it would ask for ever (-[PLSMCMetricsAgent getAllKeys]). Today it does not ask, because it takes this
//    machine for a virtual one; hide that from it (vmm-hide) and it does;
//  - CoreBrightness uses libSMC as well (CBThermalBrightnessCap). It would find an SMC without its keys and look at them once a second, for
//    nothing. Without either right it is refused and does without, as before.
//
// The structure, the same in both directions (80 bytes from IOKit and powerd, 168 from libSMC and some of powerd's calls):
//   0x00 u32 key   0x1c u32 size of the data   0x20 u32 type   0x24 u8 attributes   0x28 u8 result   0x2a u8 command   0x30 data
// The results are Apple's (names as in acidanthera/VirtualSMC, AppleSmc.h).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace opd2515_smc {

constexpr uint32_t fourCc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24 | static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16 |
           static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8 | static_cast<uint32_t>(static_cast<uint8_t>(d));
}
constexpr uint32_t kKeyHighPower = fourCc('M', 'S', 'H', 'P'), kKeyChargeLimit = fourCc('C', 'H', 'L', 'S');
constexpr uint32_t kTypeUi8 = fourCc('u', 'i', '8', ' '), kTypeUi16 = fourCc('u', 'i', '1', '6');   // the type of CHLS is our guess, nobody is known to look
constexpr size_t   kAtKey = 0x00, kAtSize = 0x1c, kAtType = 0x20, kAtAttr = 0x24, kAtResult = 0x28, kAtCommand = 0x2a, kAtData = 0x30;
constexpr size_t   kMinBytes = kAtData + 1u, kMaxBytes = 0x200;
constexpr uint8_t  kCmdRead = 5u, kCmdWrite = 6u, kCmdKeyByIndex = 8u, kCmdKeyInfo = 9u;
constexpr uint8_t  kOk = 0u, kBadCommand = 0x82u, kNoSuchKey = 0x84u, kNotWritable = 0x86u, kWrongSize = 0x87u, kBadValue = 0x89u, kNoSuchIndex = 0xb8u;
constexpr uint8_t  kAttrRead = 0x80u, kAttrWrite = 0x40u;
constexpr uint8_t  kLimitMinPct = 50u;   // with the largest distance for charging again (30) it still stays above the 20 % that are always charged

inline uint32_t getWord(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24;
}
inline void putWord(uint8_t *p, uint32_t v) {
    for (uint32_t i = 0u; i < 4u; ++i) p[i] = static_cast<uint8_t>(v >> (8u * i));
}

struct ChargeLimit { uint8_t percent, flags; };   // CHLS as macOS wrote it last

inline bool validLimit(uint8_t percent) { return percent == 0u || (percent >= kLimitMinPct && percent <= 100u); }

enum Answer { kNobodySendsThis, kAnswered, kLimitWritten };

// Who may open the client. mayAsk: Apple's own services that read keys (thermalmonitord). Refused, it tries again every second for ever; let in, it
// gets "no such key" once and goes on.
inline bool mayOpen(uint32_t type, bool mayLimit, bool mayAsk) { return type == 1u || (type == 0u && (mayLimit || mayAsk)); }

// Answers one call. The caller sees its own key and command again, never its own data. kLimitWritten: `limit` has the new values. A write that is
// refused changes nothing: the old limit stays, and the caller learns of it.
inline Answer answer(const uint8_t *in, size_t inBytes, uint8_t *out, size_t outBytes, ChargeLimit &limit, bool mayWrite) {
    if (!in || !out || inBytes < kMinBytes || inBytes > kMaxBytes || outBytes < kMinBytes || outBytes > kMaxBytes) return kNobodySendsThis;
    const uint32_t key = getWord(in + kAtKey), size = getWord(in + kAtSize);
    const uint8_t command = in[kAtCommand], first = in[kAtData], second = inBytes > kAtData + 1u ? in[kAtData + 1u] : 0u;   // `out` may be `in`
    for (size_t i = 0u; i < outBytes; ++i) out[i] = i < kAtData && i < inBytes ? in[i] : 0u;
    putWord(out + kAtSize, 0u);
    putWord(out + kAtType, 0u);
    out[kAtAttr] = 0u;
    out[kAtResult + 1u] = 0u;
    uint8_t &result = out[kAtResult];
    if (command == kCmdKeyByIndex) { result = kNoSuchIndex; return kAnswered; }   // the list of keys is empty
    const bool charge = key == kKeyChargeLimit;
    const uint32_t bytes = charge ? 2u : 1u;
    if ((!charge && key != kKeyHighPower) || outBytes < kAtData + bytes) { result = kNoSuchKey; return kAnswered; }
    if (command == kCmdWrite) {
        result = !charge || !mayWrite ? kNotWritable : size != bytes || inBytes < kAtData + bytes ? kWrongSize : !validLimit(first) ? kBadValue : kOk;
        if (result != kOk) return kAnswered;
        limit = { first, second };
        return kLimitWritten;
    }
    if (command != kCmdRead && command != kCmdKeyInfo) { result = kBadCommand; return kAnswered; }
    result = kOk;
    putWord(out + kAtSize, bytes);
    putWord(out + kAtType, charge ? kTypeUi16 : kTypeUi8);
    out[kAtAttr] = charge ? kAttrRead | kAttrWrite : kAttrRead;
    if (command == kCmdRead) {
        out[kAtData] = charge ? limit.percent : 1u;
        if (charge) out[kAtData + 1u] = limit.flags;
    }
    return kAnswered;
}

}  // namespace opd2515_smc
