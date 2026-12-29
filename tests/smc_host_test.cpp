// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for Opd2515SmcProto.h: the calls as IOKit.framework and powerd (80 bytes) and libSMC (168 bytes) make them.
#include "../board/opd2515/package/Opd2515SmcProto.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
using namespace opd2515_smc;

static ChargeLimit limit = {};
static bool allowed = true;

static Answer call(uint32_t key, uint8_t command, size_t bytes, uint8_t *out, uint32_t size = 0u, uint8_t first = 0xEEu, uint8_t second = 0xEEu) {
    uint8_t in[kMaxBytes];
    memset(in, 0xEE, sizeof(in));   // data of the caller that must not come back
    putWord(in + kAtKey, key);
    putWord(in + kAtSize, size);
    in[kAtCommand] = command;
    in[kAtData] = first;
    in[kAtData + 1u] = second;
    memset(out, 0x55, kMaxBytes);
    return answer(in, bytes, out, bytes, limit, allowed);
}

// The number as Linux' macsmc-power.c reads it from the SMC of a Mac: a u16, the percentage in the low byte, 0x100 = discharge down to it.
static unsigned linuxWord(const uint8_t *out) { return out[kAtData] | static_cast<unsigned>(out[kAtData + 1u]) << 8; }

static void highPower(size_t bytes) {
    uint8_t out[kMaxBytes];
    assert(call(kKeyHighPower, kCmdKeyInfo, bytes, out) == kAnswered && out[kAtResult] == kOk && getWord(out + kAtSize) == 1u && getWord(out + kAtType) == kTypeUi8);
    assert(call(kKeyHighPower, kCmdRead, bytes, out) == kAnswered && out[kAtResult] == kOk && out[kAtData] == 1u && out[kAtData + 1u] == 0u);
    assert(out[bytes] == 0x55u);   // nothing behind the caller's structure
    assert(call(kKeyHighPower, kCmdWrite, bytes, out, 1u, 0u) == kAnswered && out[kAtResult] == kNotWritable && out[kAtData] == 0u);
    assert(call(fourCc('C', 'L', 'W', 'K'), kCmdKeyInfo, bytes, out) == kAnswered && out[kAtResult] == kNoSuchKey && getWord(out + kAtSize) == 0u);
    assert(call(fourCc('T', 'B', '0', 'T'), kCmdRead, bytes, out) == kAnswered && out[kAtResult] == kNoSuchKey && out[kAtData] == 0u);
    // libSMC's SMCGetKeyFromIndex() returns "end of the list" only for this result; PowerlogLiteOperators asks on for ever without it
    for (uint32_t key : { 0u, kKeyHighPower, kKeyChargeLimit }) assert(call(key, kCmdKeyByIndex, bytes, out) == kAnswered && out[kAtResult] == 0xb8u);
    for (size_t i = kAtData + 1u; i < bytes; ++i) assert(out[i] == 0u);
}

static void chargeLimit(size_t bytes) {
    uint8_t out[kMaxBytes];
    limit = {};
    allowed = true;
    // powerd: the size, then the limit, then none
    assert(call(kKeyChargeLimit, kCmdKeyInfo, bytes, out) == kAnswered && out[kAtResult] == kOk && getWord(out + kAtSize) == 2u && out[kAtData] == 0u);
    assert(out[kAtAttr] == 0xc0u);
    assert(call(kKeyChargeLimit, kCmdRead, bytes, out) == kAnswered && out[kAtResult] == kOk && linuxWord(out) == 0u);
    assert(call(kKeyChargeLimit, kCmdWrite, bytes, out, 2u, 80u, 1u) == kLimitWritten && out[kAtResult] == kOk && limit.percent == 80u && limit.flags == 1u);
    assert(getWord(out + kAtKey) == kKeyChargeLimit && out[kAtCommand] == kCmdWrite && out[kAtData] == 0u && out[bytes] == 0x55u);
    assert(call(kKeyChargeLimit, kCmdRead, bytes, out) == kAnswered && getWord(out + kAtSize) == 2u && linuxWord(out) == (80u | 0x100u));
    for (size_t i = kAtData + 2u; i < bytes; ++i) assert(out[i] == 0u);
    // refused: the limit that is in force stays
    for (uint32_t size : { 0u, 1u, 4u }) assert(call(kKeyChargeLimit, kCmdWrite, bytes, out, size, 90u, 0u) == kAnswered && out[kAtResult] == kWrongSize && limit.percent == 80u);
    for (uint8_t bad : { uint8_t(1), uint8_t(49), uint8_t(101), uint8_t(255) })
        assert(call(kKeyChargeLimit, kCmdWrite, bytes, out, 2u, bad, 0u) == kAnswered && out[kAtResult] == kBadValue && limit.percent == 80u && limit.flags == 1u);
    allowed = false;
    assert(call(kKeyChargeLimit, kCmdWrite, bytes, out, 2u, 0u, 0u) == kAnswered && out[kAtResult] == kNotWritable && limit.percent == 80u);
    assert(call(kKeyChargeLimit, kCmdRead, bytes, out) == kAnswered && out[kAtResult] == kOk && out[kAtData] == 80u);
    allowed = true;
    // every step of System Settings, the lowest that is taken, then none
    for (uint8_t p : { uint8_t(80), uint8_t(85), uint8_t(90), uint8_t(95), uint8_t(100), uint8_t(50), uint8_t(0) })
        assert(call(kKeyChargeLimit, kCmdWrite, bytes, out, 2u, p, 0u) == kLimitWritten && limit.percent == p && limit.flags == 0u);
    assert(call(kKeyChargeLimit, 7u, bytes, out) == kAnswered && out[kAtResult] == kBadCommand);
    // a caller that sends one byte of the two
    uint8_t in[kMinBytes] = {};
    putWord(in + kAtKey, kKeyChargeLimit);
    putWord(in + kAtSize, 2u);
    in[kAtCommand] = kCmdWrite;
    in[kAtData] = 80u;
    assert(answer(in, sizeof(in), out, bytes, limit, true) == kAnswered && out[kAtResult] == kWrongSize && limit.percent == 0u);
}

int main() {
    assert(mayOpen(1u, false, false) && mayOpen(1u, true, false) && mayOpen(0u, true, false));
    assert(mayOpen(0u, false, true) && !mayOpen(2u, false, true));   // thermalmonitord
    assert(!mayOpen(0u, false, false) && !mayOpen(2u, true, true) && !mayOpen(0xffffffffu, true, true));
    uint8_t out[kMaxBytes];
    for (size_t bytes : { size_t(80), size_t(168) }) {
        highPower(bytes);
        chargeLimit(bytes);
    }
    ChargeLimit l = {};
    assert(call(kKeyHighPower, kCmdRead, kAtData, out) == kNobodySendsThis && answer(nullptr, 80u, out, 80u, l, true) == kNobodySendsThis &&
           answer(out, 80u, out + 80, kMaxBytes + 1u, l, true) == kNobodySendsThis);
    // the shortest structure has room for one byte: no half answer of the two
    assert(call(kKeyChargeLimit, kCmdRead, kMinBytes, out) == kAnswered && out[kAtResult] == kNoSuchKey);
    // in place, as a caller may ask it
    uint8_t both[80] = {};
    putWord(both + kAtKey, kKeyChargeLimit);
    putWord(both + kAtSize, 2u);
    both[kAtCommand] = kCmdWrite;
    both[kAtData] = 85u;
    both[kAtData + 1u] = 2u;
    assert(answer(both, sizeof(both), both, sizeof(both), l, true) == kLimitWritten && l.percent == 85u && l.flags == 2u);
    puts("smc_host_test: ALL PASSED");
}
