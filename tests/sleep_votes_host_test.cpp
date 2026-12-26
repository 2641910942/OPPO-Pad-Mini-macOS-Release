// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515SleepVotes.h with a model of the controller: it applies the enabled commands of the sleep sets and then those of the wake
// sets, as the hardware does. Register offsets of layout 3 and the bits of a command are written down from Linux rpmh-rsc.c
// (rpmh_rsc_reg_offset_ver_3_0, RSC_DRV_TCS_OFFSET 672, RSC_DRV_CMD_OFFSET 24) and tcs.h.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <vector>
#include "../board/opd2515/package/Opd2515SleepVotes.h"

using namespace opd2515_votes;

static const QcomRscLayout kV3 = {672, 24, 0x04, 0x08, 0x20, 0x24, 0x28, 0x2c, 0x34, 0x38, 0x3c};

struct Controller {
    std::map<uint32_t, uint32_t> reg;
    std::vector<uint32_t> order;
    Controller() { for (uint32_t t = 0; t < 8u; ++t) reg[672u * t + 0x28u] = 1u; }   // every set idle
    uint32_t rd(uint32_t at) { return reg[at]; }
    void wr(uint32_t at, uint32_t v) {
        // A set must not be enabled before all of its commands are there.
        for (uint32_t t = 3; t < 7u; ++t) {
            if (at != 672u * t + 0x2cu || v == 0u) continue;
            for (uint32_t c = 0; c < 16u; ++c) if (v & (1u << c)) assert(reg[672u * t + 24u * c + 0x38u] != 0u);
        }
        reg[at] = v;
        order.push_back(at);
    }
    // What the power controller holds for this processor after the sets from..from+1.
    void apply(uint32_t from, std::map<uint32_t, uint32_t> &held, bool answers) {
        for (uint32_t t = from; t < from + 2u; ++t) {
            const uint32_t on = reg[672u * t + 0x2cu];
            for (uint32_t c = 0; c < 16u; ++c) {
                if ((on & (1u << c)) == 0u) continue;
                const uint32_t cmd = 672u * t + 24u * c, msg = reg[cmd + 0x34u];
                assert((msg & 0xffu) == 8u && (msg & (1u << 16)) != 0u);   // four bytes, a write
                assert(((msg & (1u << 8)) != 0u) == answers);
                assert(((reg[672u * t + 0x20u] >> c) & 1u) == (answers ? 1u : 0u));   // waited for only on the way out
                held[reg[cmd + 0x38u]] = reg[cmd + 0x3cu];
            }
        }
    }
};

int main() {
    // The memory: the last word counts, regulators and clocks are not kept.
    static Memory m;
    m.note(0x50004u, 0x60000123u);
    m.note(0x30010u, 7u);
    m.note(0x40000u, 1u);
    m.note(0x50004u, 0x60000456u);
    assert(m.count == 2u && m.v[0].val == 0x60000456u && m.v[1].val == 7u);
    for (uint32_t i = 0; i < 100u; ++i) m.note(0x50100u + 4u * i, 0x60000001u);
    assert(m.count == Memory::kCap);   // full: refused, nothing overwritten
    assert(m.v[0].val == 0x60000456u);

    // The wake puts back what was there: a bus node with its commit bit, a rail as it was; "no vote" is not put back.
    static Memory was;
    was.note(0x50000u, 0x23fd4ff5u);   // valid, the commit bit belongs to the message it was sent with
    was.note(0x50008u, 0x40000000u);   // the last word was "nothing"
    was.note(0x30000u, 6u);
    static Table t;
    assert(t.add(0x50000u, 0x40000000u, 0x60004001u) == 0);
    assert(t.add(0x50008u, 0x40000000u, 0x60004001u) == 1);
    assert(t.add(0x30000u, 0u, 3u) == 2);
    assert(t.add(0x50010u, 0x40000000u, 0x675edd7bu) == 3);   // never voted for: keeps the value of the table
    assert(t.wakeAsBefore(was) == 2u);
    assert(t.v[0].wake == 0x63fd4ff5u && t.v[1].wake == 0x60004001u && t.v[2].wake == 6u && t.v[3].wake == 0x675edd7bu);
    assert(t.add(0x30000u, 1u, 5u) == 2 && t.count == 4u && t.v[2].sleep == 1u);   // the same name again replaces it
    t.v[2].sleep = 0u;
    t.v[2].wake = 6u;

    // Twenty votes need the second set of each direction.
    for (uint32_t i = 0; i < 16u; ++i) assert(t.add(0x50020u + 4u * i, 0x40000000u, 0x60000002u + i) == static_cast<int>(4u + i));
    Controller c;
    c.reg[672u * 3u + 0x2cu] = 0xffffu;   // left over from somebody else
    assert(setsWrite(c, kV3, t) == 20);
    std::map<uint32_t, uint32_t> held;
    c.apply(3u, held, false);
    assert(held.size() == 20u && held[0x50000u] == 0x40000000u && held[0x30000u] == 0u && held[0x5005cu] == 0x40000000u);
    c.apply(5u, held, true);
    assert(held.size() == 20u && held[0x50000u] == 0x63fd4ff5u && held[0x30000u] == 6u && held[0x5005cu] == 0x60000011u);
    for (uint32_t at : c.order) assert(at >= 672u * 3u && at < 672u * 7u);   // the active sets and the fast path are not touched

    // Taken out again: nothing is applied by a later idle.
    setsOff(c, kV3);
    held.clear();
    c.apply(3u, held, false);
    c.apply(5u, held, true);
    assert(held.empty());

    // A request on its way (enabled, not idle) keeps the controller up: refused, nothing written. Finished ones do not count.
    Controller busy;
    busy.reg[672u * 1u + 0x2cu] = 1u;
    busy.reg[672u * 1u + 0x28u] = 0u;
    assert(setsWrite(busy, kV3, t) == -16 && busy.order.empty());
    busy.reg[672u * 1u + 0x28u] = 1u;
    assert(setsWrite(busy, kV3, t) == 20);

    static Table none;
    assert(setsWrite(busy, kV3, none) == 0);
    static Table full;
    for (uint32_t i = 0; i < 32u; ++i) assert(full.add(0x50000u + 4u * i, 0u, 1u) == static_cast<int>(i));
    assert(full.add(0x60000u, 0u, 1u) == -28 && full.count == 32u);
    Controller all;
    assert(setsWrite(all, kV3, full) == 32 && all.reg[672u * 4u + 0x2cu] == 0xffffu && all.reg[672u * 6u + 0x2cu] == 0xffffu);

    printf("sleep_votes_host_test: ALL PASS\n");
    return 0;
}
