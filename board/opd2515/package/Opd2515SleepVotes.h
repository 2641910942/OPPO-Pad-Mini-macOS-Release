// SPDX-License-Identifier: BSD-2-Clause-Patent
// What this processor asks of the power controller (RPMh) while it sleeps, and what it asks for again on the way out. The controller keeps a
// "sleep" and a "wake" set for it: it applies the first when the last core is off and the second before that core runs again (Linux
// rpmh-rsc.c, tcs.h, bcm-voter.c). Tables and register order only, no kernel dependency: tests/sleep_votes_host_test.cpp.
#pragma once
#include <stdint.h>
#include "qcom/QcomRpmh.h"

namespace opd2515_votes {

constexpr uint32_t kBcmCommitBit = 1u << 30, kBcmValidBit = 1u << 29;   // tcs.h: BCM_TCS_CMD_COMMIT, _VALID
constexpr uint32_t kKindRail = 3u, kKindBus = 5u;                       // cmd-db address bits 31:16: ARC, BCM

// The last vote of every rail and bus node. RPMh keeps the last word of each processor, but cannot be asked for it.
struct Memory {
    struct Vote { uint32_t addr, val; };
    static constexpr uint32_t kCap = 64u;
    Vote v[kCap];
    uint32_t count, boot;   // all / those the boot firmware left

    void note(uint32_t addr, uint32_t val) {
        const uint32_t kind = addr >> 16;
        if (kind != kKindRail && kind != kKindBus) return;   // not the regulators and clocks
        uint32_t i = 0u;
        while (i < count && v[i].addr != addr) ++i;
        if (i >= kCap) return;
        v[i] = {addr, val};
        if (i == count) count = i + 1u;
    }
};

struct Table {
    struct Vote { uint32_t addr, sleep, wake; };
    static constexpr uint32_t kCap = 32u;   // two command sets of 16 for each direction
    Vote v[kCap];
    uint32_t count;

    int add(uint32_t addr, uint32_t sleep, uint32_t wake) {   // the place in the table, or -28 when it is full
        uint32_t i = 0u;
        while (i < count && v[i].addr != addr) ++i;
        if (i >= kCap) return -28;
        v[i] = {addr, sleep, wake};
        if (i == count) count = i + 1u;
        return static_cast<int>(i);
    }
    // Every entry wakes with what was asked for last, where that is known. A bus node whose last word was "no vote" keeps the value of the
    // table: SN4, MM1, IP0 and CO0 without any vote after the wake ended in a crash.
    uint32_t wakeAsBefore(const Memory &m) {
        uint32_t known = 0u;
        for (uint32_t i = 0u; i < count; ++i) {
            for (uint32_t k = 0u; k < m.count; ++k) {
                if (m.v[k].addr != v[i].addr) continue;
                const bool bus = (v[i].addr >> 16) == kKindBus;
                if (bus && (m.v[k].val & kBcmValidBit) == 0u) continue;
                v[i].wake = bus ? m.v[k].val | kBcmCommitBit : m.v[k].val;
                ++known;
            }
        }
        return known;
    }
};

// qcom,tcs-config of drv@2 in the live device tree: active sets 0..2, sleep 3..4, wake 5..6, fast path 7.
constexpr uint32_t kActiveSets = 3u, kSleepSet = 3u, kWakeSet = 5u, kSetsEach = 2u, kPerSet = 16u;
constexpr uint32_t kMsgWrite = 8u | 1u << 16, kMsgAnswer = 1u << 8;   // rpmh-rsc.c: CMD_MSGID_LEN, _WRITE, _RESP_REQ

template <class Io> void setsOff(Io &io, const QcomRscLayout &l) {
    for (uint32_t t = kSleepSet; t < kWakeSet + kSetsEach; ++t) io.wr(l.tcs_stride * t + l.cmd_enable, 0u);
}

// Io: uint32_t rd(offset), void wr(offset, value), from the start of the TCS block. Returns how many votes were written, or -16 while a request
// is still under way: it keeps the controller up. The enables come last, so that no half-written set can be applied.
template <class Io> int setsWrite(Io &io, const QcomRscLayout &l, const Table &table) {
    if (table.count == 0u) return 0;
    for (uint32_t t = 0u; t < kActiveSets; ++t) {
        const uint32_t at = l.tcs_stride * t;
        if (io.rd(at + l.cmd_enable) != 0u && (io.rd(at + l.status) & 1u) == 0u) return -16;
    }
    setsOff(io, l);
    for (uint32_t t = kSleepSet; t < kWakeSet + kSetsEach; ++t) io.wr(l.tcs_stride * t + l.wait_for_cmpl, 0u);
    for (uint32_t i = 0u; i < table.count; ++i) {
        for (uint32_t wake = 0u; wake < 2u; ++wake) {
            const uint32_t cmd = l.tcs_stride * ((wake ? kWakeSet : kSleepSet) + i / kPerSet) + l.cmd_stride * (i % kPerSet);
            io.wr(cmd + l.cmd_msgid, kMsgWrite | (wake ? kMsgAnswer : 0u));
            io.wr(cmd + l.cmd_addr, table.v[i].addr);
            io.wr(cmd + l.cmd_data, wake ? table.v[i].wake : table.v[i].sleep);
        }
    }
    for (uint32_t t = 0u; t < kSetsEach; ++t) {
        const uint32_t have = table.count > kPerSet * t ? table.count - kPerSet * t : 0u;
        const uint32_t mask = have >= kPerSet ? 0xffffu : (1u << have) - 1u;
        // Every wake command has to be done before the next one and before the processor runs: without this the registers behind the
        // configuration network were read while it was still off, which ends in a reset of the SoC.
        io.wr(l.tcs_stride * (kWakeSet + t) + l.wait_for_cmpl, mask);
        io.wr(l.tcs_stride * (kSleepSet + t) + l.cmd_enable, mask);
        io.wr(l.tcs_stride * (kWakeSet + t) + l.cmd_enable, mask);
    }
    return static_cast<int>(table.count);
}

} // namespace opd2515_votes
