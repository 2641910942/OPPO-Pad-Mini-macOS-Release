// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515UfsParkProto.h against a model of the storage controller. The model's rules are those of the UFSHCI standard (HCE.HCS bits,
// IS bits 5/6/10, UIC commands 0x17/0x18, UPMCRS 1 = PWR_LOCAL) and of Linux ufs-qcom.c and gcc-alor.c: a register of the controller answers only
// while its AHB clock runs, the link can only wake with its clocks and the reference clock on. The state of the link is what Linux reads in
// ufs_qcom_check_hibern8(): DME_GET (0x01) of MPHY_TX_FSM_STATE (0x41), lane 0; 1 = HIBERN8 (ufs-qcom.h). The other states: enum tx_fsm_state of
// U-Boot's ufshcd-dwc.h, 0 disabled, 2 SLEEP, 3 STALL, 4 LS-BURST, 5 HS-BURST. An exit with an error of the link or without an end: broken, as in
// Linux ufshcd_uic_pwr_ctrl().
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <map>
#include "../board/opd2515/package/Opd2515UfsParkProto.h"

using namespace opd2515_ufs_park_proto;

struct Model {
    std::map<uint32_t, uint32_t> r, clk;
    uint64_t now = 0;
    bool asleep = false, refuseEnter = false, stuckClock = false;
    bool staysAwake = false;           // with enterFault: the error is reported, but the link never fell asleep
    bool mute = false;                 // its state cannot be read
    uint32_t awakeAs = 5u;             // what it says when it is not in hibernate
    bool wakesAnyway = false;          // with failExits: refused, but the link is awake a moment later
    int exitFault = 0;                 // our end wakes, but: -2 no end of the command, -4 no end of the change, -5 an error of the link
    uint64_t slowUntil = 0;            // a clock branch says "off" until then
    int enterFault = 0;                // -4: the link goes to sleep but its interrupt never comes; -5: the controller reports an error of the link
    uint64_t sleptAt = 0, refClkAt = 0;
    int failExits = 0, exits = 0, refused = 0, asked = 0;
    Model() {
        r[0x18] = 0x1003u;             // the controller's own hibernate is on
        r[0x24] = 0x00000fffu;         // interrupts
        r[0x30] = 0x0000010fu;         // chip, both lists, UIC ready, last mode change fine
        r[0xdc] = 0x05000006u;         // reference clock of the chip on (bit 26)
        r[0x2700] = r[0x270c] = 5u;
        const uint32_t on[] = {0x06c, 0x030, 0x0d8, 0x02c, 0x07c, 0x0bc, 0x018, 0x0f0, 0x028};
        for (uint32_t o : on) clk[o] = 0x00000001u;
        clk[0x068] = 0x100u; clk[0x0ec] = 0x200u; clk[0x058] = 0x300u;   // sources of the symbol clocks: the PHY (0)
    }
    bool runs(uint32_t o) { return (clk[o] & 1u) != 0u; }
    uint32_t hc(uint32_t o) { assert(runs(0x028)); return r[o]; }
    void hc(uint32_t o, uint32_t v) {
        assert(runs(0x028));           // an access without this clock hangs the bus
        if (o == 0x20u) { r[o] &= ~v; return; }   // write one to clear
        if (o == 0xdcu && ((r[o] ^ v) >> 26 & 1u) != 0u) {   // the memory chip's clock
            if (v >> 26 & 1u) refClkAt = now;
            else assert(asleep && now - sleptAt >= 50u);     // ufs-qcom.c: 50 us after the link fell asleep, or what the chip asks for and 10 more
        }
        r[o] = v;
        if (o != 0x90u) return;
        assert(r[0x24] == 0u);         // nobody else serves the end of the command
        r[0x20] |= 1u << 10;
        if (v == 0x01u) {
            assert(r[0x94] == 0x00410000u && r[0x18] == 0u);
            if (mute) r[0x98] = 1u;
            else r[0x9c] = asleep ? 1u : awakeAs;
            return;
        }
        if (v == 0x17u) {
            assert(!asleep && r[0x18] == 0u);     // the automatic one is off, or both would move the link
            if (refuseEnter) { r[0x98] = 1u; return; }
            asleep = !staysAwake;
            sleptAt = now;
            if (enterFault != -4) r[0x20] |= 1u << 6;
            if (enterFault == -5) r[0x30] |= 5u << 8;       // UPMCRS = PWR_FATAL_ERROR
        } else {
            assert(v == 0x18u && r[0x18] == 0u);  // not while the automatic one is on
            if (!asleep) { ++refused; r[0x98] = 1u; return; }
            const uint32_t all[] = {0x06c, 0x030, 0x0d8, 0x02c, 0x07c, 0x0bc, 0x018, 0x0f0};
            for (uint32_t c : all) assert(runs(c));
            assert(clk[0x068] == 0x100u && clk[0x0ec] == 0x200u && clk[0x058] == 0x300u);
            assert((r[0xdc] >> 26) & 1u);
            assert(refClkAt == 0u || now - refClkAt >= 50u);      // the memory chip's clock is steady before the link wakes
            ++exits;
            if (failExits > 0) { --failExits; asleep = !wakesAnyway; r[0x98] = 1u; return; }
            asleep = false;
            if (exitFault == -2) r[0x20] &= ~(1u << 10);
            if (exitFault == -2 || exitFault == -4) return;
            r[0x20] |= 1u << 5;
            r[0x30] = (r[0x30] & ~(7u << 8)) | (exitFault == -5 ? 5u : 1u) << 8;
        }
    }
    uint32_t gcc(uint32_t o) { return clk[o] | ((stuckClock || now < slowUntil) && o == 0x018u ? 1u << 31 : 0u); }
    void gcc(uint32_t o, uint32_t v) {
        if ((o == 0x068u || o == 0x0ecu || o == 0x058u) && (v & 3u) == 2u) {   // moved to the crystal while the branch still runs
            assert(asleep && runs(o == 0x068u ? 0x030u : o == 0x0ecu ? 0x0d8u : 0x02cu));
        }
        if ((v & 1u) == 0u) assert(asleep);
        if (o == 0x028u && (v & 1u) == 0u) {
            const uint32_t before[] = {0x06c, 0x030, 0x0d8, 0x02c, 0x07c, 0x0bc, 0x018, 0x0f0};
            for (uint32_t c : before) assert(!runs(c));   // the last one off
        }
        clk[o] = v;
    }
    uint64_t us() { return ++now; }
    void waitUs(uint32_t n) { now += n; }
    void beforeWake() { assert(asleep && runs(0x028) && runs(0x018) && r[0x24] == 0u); ++asked; }
};

static void same(Model &m) {   // everything as before the sleep
    Model fresh;
    assert(!m.asleep && m.r[0x18] == fresh.r[0x18] && m.r[0x24] == fresh.r[0x24] && m.r[0xdc] == fresh.r[0xdc]);
    for (auto &c : fresh.clk) assert(m.clk[c.first] == c.second);
}

int main() {
    {   // there and back, twice
        Model m;
        State s = {};
        for (int i = 0; i < 2; ++i) {
            assert(park(m, s, kUfsParkAll) == 0 && s.parked && m.asleep);
            for (uint32_t o : {0x06cu, 0x030u, 0x0d8u, 0x02cu, 0x07cu, 0x0bcu, 0x018u, 0x0f0u, 0x028u}) assert(!m.runs(o));
            assert(((m.r[0xdc] >> 26) & 1u) == 0u);
            assert(park(m, s, kUfsParkAll) == -10);
            assert(unpark(m, s) == 0 && m.asked == i + 1);
            same(m);
        }
        assert(unpark(m, s) == 1);
    }
    {   // the author's default: the controller's own hibernate was never on
        Model m;
        State s = {};
        m.r[0x18] = 0u;
        assert(park(m, s, kUfsParkAll) == 0 && unpark(m, s) == 0 && m.r[0x18] == 0u);
    }
    {   // a request under way, or no link: refused, nothing touched
        Model m;
        State s = {};
        m.r[0x58] = 1u << 7;
        assert(park(m, s, kUfsParkAll) == -11 && !s.parked);
        same(m);
        m.r[0x58] = 0u;
        m.r[0x30] = 0x10eu;
        assert(park(m, s, kUfsParkAll) == -12);
        same(m);
    }
    {   // the link does not want to sleep: the clocks stay on, the interrupts come back
        Model m;
        State s = {};
        m.refuseEnter = true;
        assert(park(m, s, kUfsParkAll) == -3 && !s.parked);
        same(m);
    }
    for (int fault : {-4, -5}) {   // it took the command, then something went wrong: the link sleeps, and nobody else would wake it
        for (int fails : {0, 2, 3}) {
            Model m;
            State s = {};
            m.enterFault = fault;
            m.failExits = fails;
            assert(park(m, s, kUfsParkAll) == fault && !s.parked && m.exits == (fails < 2 ? 1 : 3));
            assert(m.asleep == (fails == 3) && m.r[0x24] == 0xfffu && m.r[0x18] == 0x1003u && m.runs(0x028));
            assert(unpark(m, s) == 1 && m.asked == 0);     // asleep still: one more try after the wake
            same(m);
            m.enterFault = 0;
            assert(park(m, s, kUfsParkAll) == 0 && unpark(m, s) == 0);   // and the next sleep is an ordinary one
        }
        Model m;
        State s = {};
        m.enterFault = fault;
        m.failExits = 6;
        assert(park(m, s, kUfsParkAll) == fault && m.asleep && (m.r[0x30] & 0xbu) == 0xbu);   // the status alone does not show it
        assert(lost(unpark(m, s), m.r[0x30]));
    }
    for (int fault : {-4, -5}) {   // it reported an error, but the link never fell asleep: nothing is lost, and no command is sent that would be refused
        Model m;
        State s = {};
        m.enterFault = fault;
        m.staysAwake = true;
        assert(park(m, s, kUfsParkAll) == fault && !s.parked && !s.asleep && m.exits == 0 && m.refused == 0);
        same(m);
        assert(!lost(unpark(m, s), m.r[0x30]));
        // read only on the second look, after the wake
        m.mute = true;
        assert(park(m, s, kUfsParkAll) == fault && s.asleep && m.refused == 3);
        m.mute = false;
        assert(!lost(unpark(m, s), m.r[0x30]) && m.refused == 3 && !s.asleep);
        same(m);
        // never: then it counts as lost, as before
        m.mute = true;
        assert(park(m, s, kUfsParkAll) == fault && lost(unpark(m, s), m.r[0x30]));
        assert(m.r[0x18] == 0x1003u && m.r[0x24] == 0xfffu);
    }
    for (uint32_t state = 0u; state < 8u; ++state) {   // which of the states count as awake
        Model m;
        State s = {};
        m.enterFault = -5;
        m.staysAwake = true;
        m.awakeAs = state;
        assert(park(m, s, kUfsParkAll) == -5);
        assert(lost(unpark(m, s), m.r[0x30]) == (state < 2u || state > 5u));
    }
    for (int fault : {-2, -4, -5}) for (uint32_t state : {3u, 5u}) {   // the way back ends in an error: our end is awake, of the memory chip nobody knows
        Model m;
        State s = {};
        m.awakeAs = state;
        assert(park(m, s, kUfsParkAll) == 0);
        m.exitFault = fault;
        assert(lost(unpark(m, s), m.r[0x30]) && s.failed);
        assert(m.r[0x18] == 0x1003u && m.r[0x24] == 0xfffu);
        // the same inside park(), after an "enter" that never ended: not taken for healthy after the sleep either
        Model n;
        State t = {};
        n.awakeAs = state;
        n.enterFault = -4;
        n.exitFault = fault;
        assert(park(n, t, kUfsParkAll) == -4 && t.asleep && t.failed && (n.r[0x30] & 0xbu) == 0xbu);
        assert(lost(unpark(n, t), n.r[0x30]));
        // an "exit" that works is the proof; after it the link may be asked again
        n.asleep = true;
        n.exitFault = n.enterFault = 0;
        assert(!lost(unpark(n, t), n.r[0x30]) && !t.failed && !t.asleep);
        same(n);
    }
    {   // the way back is refused after an ordinary sleep, but the link is awake: its state says so before the second try
        Model m;
        State s = {};
        assert(park(m, s, kUfsParkAll) == 0);
        m.failExits = 1;
        m.wakesAnyway = true;
        assert(unpark(m, s) == 0 && m.exits == 1 && m.refused == 0);
        same(m);
    }
    {   // an error of an earlier sleep says nothing about this one
        Model m;
        State s = {};
        s.failed = true;
        m.enterFault = -5;
        m.staysAwake = true;
        assert(park(m, s, kUfsParkAll) == -5 && !s.asleep && !lost(unpark(m, s), m.r[0x30]));
    }
    {   // lost once and brought back by a reset of the controller: the next sleep is an ordinary one, clocks included
        Model m;
        State s = {};
        m.enterFault = -4;
        m.failExits = 6;
        assert(park(m, s, kUfsParkAll) == -4 && lost(unpark(m, s), m.r[0x30]) && s.asleep);
        m.asleep = false;
        m.enterFault = 0;
        assert(park(m, s, kUfsParkAll) == 0 && !m.runs(0x028) && unpark(m, s) == 0);
        same(m);
    }
    {   // what the caller makes of it after the wake: the same status whatever became of the parking
        assert(!lost(0, 0x10fu) && !lost(1, 0x10fu) && !lost(1, ~0u));
        assert(lost(-3, 0x10fu) && lost(-6, 0x10eu));
        for (int back : {0, 1}) for (uint32_t link : {0u, 0x10eu, 0x10du, 0x107u}) assert(lost(back, link));
    }
    {   // the way back needs a second and a third try; after that the caller is told
        Model m;
        State s = {};
        assert(park(m, s, kUfsParkAll) == 0);
        m.failExits = 2;
        assert(unpark(m, s) == 0 && m.exits == 3);
        same(m);
        assert(park(m, s, kUfsParkAll) == 0);
        m.failExits = 3;
        m.exits = 0;
        assert(unpark(m, s) == -3 && m.exits == 3);
    }
    {   // a clock that does not start is reported, and the wait ends
        Model m;
        State s = {};
        assert(park(m, s, kUfsParkAll) == 0);
        m.stuckClock = true;
        assert(unpark(m, s) == -26 && m.now < 5000u);
    }
    {   // one that was only slow runs when the link is awake: nothing is lost
        Model m;
        State s = {};
        assert(park(m, s, kUfsParkAll) == 0);
        m.slowUntil = m.now + 540u;
        assert(unpark(m, s) == 0 && m.now > m.slowUntil);
        same(m);
    }
    {   // only the link, no clock
        Model m;
        State s = {};
        assert(park(m, s, 0u) == 0 && m.asleep && m.runs(0x028) && m.runs(0x06c) && unpark(m, s) == 0);
        same(m);
    }
    printf("ufs_park_host_test: ALL PASS\n");
    return 0;
}
