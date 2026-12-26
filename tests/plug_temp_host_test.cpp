// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of Opd2515PlugTemp.h: the temperature of the USB socket. Expected values: the stock driver's voltage table
// "855" (op_charge.h:362 con_temp_855, :511 con_volt_855), its own log on this tablet, and "oplus_spec,usbtemp_*" of the device tree
// (live.dts:38053-38077) as used in oplus_mms_wired.c.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstdlib>

#include "../board/opd2515/package/Opd2515ChargeGuard.h"
#include "../board/opd2515/package/Opd2515PlugTemp.h"
#include "../board/opd2515/package/Opd2515PowerProto.h"

using namespace opd2515_plug;

namespace {

// What the converter gives for a voltage at the pin when it measures against the 1.875 V of the pull-up.
int32_t deciAt(uint32_t mv) {
    int32_t d = 0;
    assert(opd2515_power::scaleVadc7ThermDeciC(static_cast<uint16_t>(mv * 0x4000u / 1875u), d));
    return d;
}

void testReading() {
    static const struct { int32_t c; uint16_t mv; } kStock[] = {
        {0, 1465}, {25, 938}, {30, 829}, {40, 631}, {48, 497}, {54, 412}, {57, 375}, {60, 341}, {65, 290}, {69, 255}, {80, 179}, {100, 96}, {125, 46},
    };
    for (const auto &s : kStock) assert(abs(deciAt(s.mv) - s.c * 10) <= (s.c <= 69 ? 5 : 10));   // there a millivolt is nearly a degree
    // Android on this tablet, 3.8 s after the start: "usbtemp_volt_l[928], usb_temp_l[25], usbtemp_volt_r[929], usb_temp_r[25] temp[250]"
    assert(deciAt(928) / 10 == 25 && deciAt(929) / 10 == 25);
    // Channels 0x74b and 0x749: PMIC 7, with the pull-up, 200 us.
    const uint8_t cur[7] = {};
    opd2515_power::Adc5Gen3ImmediateCfg cfg = {};
    opd2515_power::buildAdc5Gen3ImmediateCfg(opd2515_power::kAdc5ChPlugL, cur, cfg);
    assert(cfg.regs[0] == 7u && cfg.regs[5] == 0x4bu && cfg.regs[6] == 2u);
    opd2515_power::buildAdc5Gen3ImmediateCfg(opd2515_power::kAdc5ChPlugR, cur, cfg);
    assert(cfg.regs[0] == 7u && cfg.regs[5] == 0x49u);
    // Only the left one comes in over a GPIO and waits for it. Linux 6.12, qcom,spmi-vadc.h: 0x49 is ADC7_AMUX_THM6_100K_PU, 0x4b
    // ADC7_GPIO2_100K_PU; the device tree's "gpio18" does not exist on a PMIC with eight (pinctrl-spmi-gpio.c:1208).
    // The battery's connector is measured over a GPIO as well: PMIC 1, "sys_therm_12_gpio2" (live.dts:14669), channel 0x149.
    using namespace opd2515_power;
    const uint16_t own[] = {0x044u, 0x045u, 0x144u, 0x146u, 0x148u, 0x747u, kAdc5ChPlugR};
    for (uint16_t ch : own) assert(adcPinOf(ch) >= kAdcPinCount);
    // Their pins: 0x8800 + 0x100 for every pin after the first; without a pull and high impedance (live.dts:15347-15353). The
    // numbers of the pulls: Linux 6.12, pinctrl-spmi-gpio.c:79-80 and :110.
    assert(kAdcPinCount == 2u && adcPinOf(kAdc5ChPlugL) == 0u && adcPinOf(0x149u) == 1u);
    assert(kAdcPins[0].ppid == (7u << 8 | (0x88u + 5u)) && kAdcPins[1].ppid == (1u << 8 | (0x88u + 1u)));
    for (unsigned pull = 0u; pull < 8u; ++pull) {
        assert(plugPinAsStock(static_cast<uint8_t>(pull), 0x00u) == (pull == 5u) && !plugPinAsStock(static_cast<uint8_t>(pull), 0x80u));
    }
    // Nothing there reads -40 C, a short circuit 127 C.
    assert(!plausible(deciAt(1870)) && !plausible(deciAt(5)) && plausible(250) && plausible(999) && !plausible(1000));
}

// A PMIC pin: what is written arrives, or not.
struct Pin {
    uint8_t reg[256] = {};
    bool deaf = false, unreadable = false;
    unsigned writes = 0u;
    opd2515_power::PlugPin p = {};
    bool settle(bool ours) {
        return opd2515_power::plugPinSettle(p, ours,
            [&](uint8_t r, uint8_t *v) { *v = reg[r]; return unreadable ? -3 : 0; },
            [&](uint8_t r, uint8_t v) {
                assert(r == 0x42u || r == 0x46u);
                assert(r != 0x46u || deaf || (reg[0x42] & 7u) == 5u);      // the pull first
                writes++;
                if (!deaf) reg[r] = v;
                return 0;
            });
    }
};

void testPins() {
    // Why: the pull-up of the converter is 100 kOhm at 1.875 V. 30 uA more from the pin make a contact of 69 C read cooler than 40, and
    // 10 uA away one of 40 C hotter than 57.
    const auto reads = [](double c, double ua) {
        const double r = opd2515_power::kAdcMap7_100k_Ohms[static_cast<int>(c) + 40], v = 1.875 * r / (r + 1e5) + ua * 1e-6 * r * 1e5 / (r + 1e5);
        return deciAt(static_cast<uint32_t>(v * 1000.0));
    };
    assert(abs(reads(69, 0) - 690) < 10 && reads(69, 30) < 400 && reads(40, -10) > 570);
    // As the stock system has it: nothing is written, and the first look counts.
    Pin a;
    a.reg[0x42] = 5u;
    assert(a.settle(true) && a.settle(false) && a.writes == 0u);
    // Every other state is set once and read back at the next look; what was found stays known, other bits stay.
    for (unsigned pull = 0u; pull < 8u; ++pull) for (unsigned en = 0u; en < 2u; ++en) {
        if (pull == 5u && en == 0u) continue;
        Pin b;
        b.reg[0x42] = static_cast<uint8_t>(0x40u | pull);
        b.reg[0x46] = static_cast<uint8_t>(0x01u | en << 7);
        b.reg[0x40] = 0x12u;
        assert(!b.settle(true) && b.settle(true) && b.settle(true) && b.writes == 2u);
        assert(b.reg[0x42] == 0x45u && b.reg[0x46] == 0x01u && b.reg[0x40] == 0x12u);
        assert(b.p.foundPull == (0x40u | pull) && b.p.foundEn == (0x01u | en << 7) && b.p.tries == 1u);
        // Not ours: nothing is written, and the thermistor is not believed.
        Pin f;
        f.reg[0x42] = static_cast<uint8_t>(pull);
        f.reg[0x46] = static_cast<uint8_t>(en << 7);
        for (int i = 0; i < 10; ++i) assert(!f.settle(false));
        assert(f.writes == 0u);
    }
    // It does not stay: three tries, then the thermistor counts as not read. It cannot be read: the same, without a write.
    Pin d;
    d.deaf = true;
    for (int i = 0; i < 100; ++i) assert(!d.settle(true));
    assert(d.writes == 6u);
    Pin u;
    u.reg[0x42] = 5u;
    u.unreadable = true;
    assert(!u.settle(true) && u.writes == 0u && !u.p.seen);
}

struct Rig {
    Plug p = {};
    Look l = {};
    Rig(int32_t batt, int32_t ma) {
        l.now = 1000000u;
        l.there = l.battKnown = l.ok[0] = l.ok[1] = true;
        l.battDeciC = batt;
        l.ibatMa = ma;
    }
    uint32_t look(int32_t left, int32_t right, uint32_t ms = 500u) {
        l.now += ms;
        l.deciC[0] = left;
        l.deciC[1] = right;
        return step(p, l);
    }
    uint32_t hold(int32_t left, int32_t right, unsigned n) {
        uint32_t ev = 0u;
        for (unsigned i = 0u; i < n; ++i) ev |= look(left, right);
        return ev;
    }
    uint8_t now() const { return cap(p, l.now); }
};

void testHot() {
    // 57 C with up to 5 A into the battery, 69 C above; three looks.
    Rig a(400, 3000);
    a.hold(350, 350, 4);
    assert(a.now() == 61u && fine(a.p, a.l.now));
    // slowly up to 56.9: 12 C over the battery and 54 C mean 3 A at most, but go on
    uint32_t ev = 0u;
    for (int32_t t = 350; t <= 569; t += 3) ev |= a.look(t, 350);
    assert((ev & kEvTrip) == 0u && (ev & kEvCool) != 0u && a.now() == 30u && !fine(a.p, a.l.now));
    assert(a.look(570, 350) == 0u && a.look(570, 350) == 0u);
    assert(a.look(570, 350) == kEvTrip && a.now() == 0u);

    Rig b(400, 8000);
    b.hold(400, 400, 4);
    ev = 0u;
    for (int32_t t = 400; t <= 599; t += 2) ev |= b.look(400, t);
    assert(ev == 0u && b.now() == 61u);            // 57 C is allowed here
    for (int32_t t = 600; t <= 689; t += 2) ev |= b.look(400, t);
    assert(ev == kEvCool && b.now() == 30u);       // 20 C over the battery
    assert(b.hold(400, 690, 2) == 0u && b.look(400, 690) == kEvTrip);

    // One odd reading is nothing.
    Rig c(300, 3000);
    c.hold(310, 310, 4);
    for (int i = 0; i < 20; ++i) { assert(c.look(900, 310) == 0u); assert(c.look(310, 310) == 0u); }
    assert(c.now() == 61u);

    // A battery above 50 C: 7 C more than it, 12 at high current.
    Rig d(520, 3000);
    d.hold(530, 530, 4);
    assert(d.hold(580, 580, 5) == kEvCool);        // 58 C, but only 6 above the battery
    assert(d.hold(591, 580, 3) == kEvTrip);
}

void testRise() {
    // 3 C within a second and a half and 12 C hotter than the battery: a bad contact long before 57 C.
    Rig a(300, 3000);
    a.hold(425, 310, 4);
    uint32_t ev = a.look(440, 310);
    ev |= a.look(456, 310);
    ev |= a.look(470, 310);
    assert((ev & kEvTrip) == 0u);
    assert((a.look(484, 310) & kEvTrip) != 0u);
    // The same distance reached slowly only limits the current.
    Rig b(300, 3000);
    ev = 0u;
    for (int32_t t = 310; t <= 440; t += 2) ev |= b.look(t, 310);
    assert(ev == kEvCool);
    // At high current the distance has to be 24 C.
    Rig c(300, 9000);
    c.hold(425, 310, 4);
    assert(c.look(440, 310) == 0u && c.look(456, 310) == 0u && c.look(470, 310) == 0u);
    // A sensor that comes back has not risen from zero.
    Rig d(200, 3000);
    d.l.ok[0] = false;
    d.hold(0, 210, 3);
    d.l.ok[0] = true;
    assert((d.hold(330, 210, 2) & kEvTrip) == 0u);
}

void testCurrentDrops() {
    // Heated by 9 A to 62 C. When the current falls the limit is not 57 C at once: the plug gets 30 s to cool.
    Rig a(400, 9000);
    for (int32_t t = 400; t <= 620; t += 2) (void)a.look(t, t);
    a.l.ibatMa = 3000;
    uint32_t ev = 0u;
    for (int i = 0; i < 50; ++i) ev |= a.look(620 - i, 620 - i);
    assert((ev & kEvTrip) == 0u);
    // But not when it gets hotter all the same.
    Rig b(400, 9000);
    for (int32_t t = 400; t <= 620; t += 2) (void)b.look(t, t);
    b.l.ibatMa = 3000;
    ev = 0u;
    for (int i = 0; i < 12; ++i) ev |= b.look(620 + 4 * i, 620);
    assert((ev & kEvTrip) != 0u);
}

// A look that says "too hot" is taken twice more at once. again: what the two contacts read then.
uint32_t hard(Rig &r, int32_t left, int32_t right, int32_t leftAgain, unsigned *more = nullptr) {
    r.l.now += 500u;
    r.l.deciC[0] = left;
    r.l.deciC[1] = right;
    unsigned n = 0u;
    const uint32_t ev = lookHard(r.p, r.l, [&](Look &l) { l.deciC[0] = leftAgain; l.now += kAgainMs; n++; });
    if (more) *more = n;
    return ev;
}

void testHotAtOnce() {
    // Stock: three of three within 10 ms, then the charger's input goes off (oplus_mms_wired.c:3680-3812). Not only the pumps.
    unsigned n = 9u;
    Rig a(350, 3000);
    assert(hard(a, 350, 350, 350, &n) == 0u && n == 0u);
    assert(hard(a, 570, 350, 571, &n) == kEvTrip && n == 2u && a.p.tripped && a.now() == 0u);
    // One odd reading, however high, is nothing.
    Rig b(300, 3000);
    for (int i = 0; i < 50; ++i) assert(hard(b, i % 2 ? 1200 : 900, 310, 310, &n) == 0u && n == 1u);
    assert(b.now() == 61u && !b.p.tripped);
    // A fast rise, too, and the quick looks do not shorten the time over which it is measured.
    Rig c(300, 3000);
    for (int i = 0; i < 4; ++i) (void)hard(c, 425, 310, 425);
    assert(hard(c, 440, 310, 440) == 0u && hard(c, 456, 310, 457) == kEvTrip);
    // Nothing plugged in: nothing to do.
    Rig d(300, 3000);
    d.l.there = false;
    assert(hard(d, 900, 900, 900, &n) == 0u && n == 0u && !d.p.tripped);
}

void testBack() {
    // Four hours for the same plug, however cool it is (USBTEMP_RECOVER_INTERVAL); after five minutes the stock driver only closes CC again.
    Rig a(350, 3000);
    (void)a.hold(600, 350, 3);
    assert(a.now() == 0u && a.p.tripped);
    a.l.ibatMa = -500;
    const unsigned kFourHours = 4u * 3600u * 2u;
    assert(a.hold(360, 350, kFourHours - 1u) == 0u && a.p.tripped && a.now() == 0u);
    assert(a.hold(360, 350, 1) == kEvBack && a.now() == 61u && !a.p.tripped);
    // Then it has to be cool: 48 C or less, 6 C over the battery or less.
    Rig b(350, 3000);
    (void)b.hold(600, 350, 3);
    assert(b.hold(485, 350, kFourHours + 100u) == 0u && b.p.tripped);
    assert(b.hold(410, 350, 3) == kEvBack && !b.p.tripped);
    // Pulled out while hot: the next plug has to be seen cool, too, but need not wait.
    Rig c(350, 3000);
    (void)c.hold(600, 350, 3);
    assert(nearHot(c.p));
    c.l.there = false;
    (void)c.look(0, 0);
    assert(!nearHot(c.p));                                      // nothing to look at
    c.l.there = true;
    assert(c.look(600, 350) == 0u && c.now() == 0u && c.p.tripped);
    assert(c.hold(380, 350, 3) == kEvBack && c.now() == 61u);
}

void testInner() {
    // oplus_ap_voocphy.c:6171-6246, oplus_chg_ufcs.c:2207-2252: 80 C at one of the connectors inside. Three looks: no pumps while it is so. Ten:
    // none until the plug is pulled. The socket's own state and the 5 V stay as they are.
    for (unsigned which = 0u; which < 2u; ++which) {
        Rig a(300, 3000);
        a.l.innerOk[0] = a.l.innerOk[1] = true;
        a.l.innerDeciC[0] = a.l.innerDeciC[1] = 400;
        const auto look = [&](int32_t t) { a.l.innerDeciC[which] = t; return hard(a, 310, 310, 310); };
        for (int i = 0; i < 20; ++i) assert(look(799) == 0u);
        assert(a.now() == 61u && a.p.innerDeciC == 799 && hotIcl(a.p, -1) == -1);
        // At once, and an odd reading is nothing.
        a.l.innerDeciC[which] = 1200;
        assert(lookHard(a.p, a.l, [&](Look &l) { l.innerDeciC[which] = 400; }) == 0u && a.now() == 61u && a.p.inner == 0u);
        assert(look(800) == 0u && a.now() == 0u && hotIcl(a.p, 3000000) == kHotIclUa && nearHot(a.p));
        assert(look(790) == 0u && a.now() == 61u && !a.p.innerOver);
        for (int i = 0; i < 9; ++i) assert(look(900) == 0u);
        assert(look(1100) == kEvInner && a.p.innerOver && !a.p.tripped);                 // 100 C is no odd reading here
        for (int i = 0; i < 1000; ++i) assert(look(300) == 0u);
        assert(a.now() == 0u && hotIcl(a.p, -1) == kHotIclUa);
        a.l.there = false;
        (void)look(300);
        a.l.there = true;
        assert(look(300) == 0u && a.now() == 61u && hotIcl(a.p, -1) == -1);
        // Unread is not cool, and not hot. Only the other one read: it counts.
        (void)look(850);
        a.l.innerOk[0] = a.l.innerOk[1] = false;
        for (int i = 0; i < 100; ++i) assert(look(0) == 0u);
        assert(a.now() == 0u && !a.p.innerOver && a.p.innerDeciC == kNoDeciC);
        a.l.innerOk[which] = true;
        assert(look(850) == 0u && look(300) == 0u && a.now() == 61u);
    }
    // Never read: as before.
    Rig b(300, 3000);
    for (int i = 0; i < 100; ++i) assert(hard(b, 310, 310, 310) == 0u);
    assert(b.now() == 61u);
}

void testUnread() {
    // Nobody knows the temperature: 3 A at most, and not "fine" (which the 480 mOhm cable needs).
    Rig a(300, 3000);
    a.l.ok[0] = a.l.ok[1] = false;
    assert(a.hold(0, 0, 10) == 0u && a.now() == 30u && !fine(a.p, a.l.now));
    a.l.ok[1] = true;
    assert(a.hold(0, 310, 10) == 0u && a.now() == 30u);         // one contact is not enough
    assert(a.hold(0, 580, 3) != 0u && a.now() == 0u);           // but it can be hot
    Rig b(300, 3000);
    (void)b.hold(310, 310, 3);
    b.l.ok[0] = b.l.ok[1] = false;
    assert(b.hold(0, 0, 6) == 0u && b.now() == 61u);            // three seconds
    assert(b.hold(0, 0, 1) == 0u && b.now() == 30u);
}

// A contact that goes on getting hotter with the input off (a plug that is burning). Nothing comes back, whatever the thermistors read by then:
// 100 C and more, or nothing.
struct Ramp { int32_t from, perLook, to; };
int32_t at(const Ramp &r, int i) { const int32_t t = r.from + r.perLook * i; return t > r.to ? r.to : t; }

void runaway(int32_t batt, int32_t ma, Ramp left, Ramp right, bool lostOver100) {
    Rig a(batt, ma);
    int trip = -1;
    for (int i = 0; i < 400; ++i) {
        const int32_t l = at(left, i), r = at(right, i);
        a.l.ok[0] = !(lostOver100 && l >= 1000);
        a.l.ok[1] = !(lostOver100 && r >= 1000);
        const uint32_t ev = a.look(l, r);
        if (ev & kEvTrip) { assert(trip < 0); trip = i; a.l.ibatMa = 0; }
        assert((ev & (kEvBack | kEvBackOne)) == 0u);
        if (trip >= 0) assert(a.p.tripped && a.now() == 0u);
        else assert(l < 770 && r < 770);                        // tripped at 69 C at the latest, or three looks later
    }
    assert(trip >= 0);
}

void testRunaway() {
    const bool kLost[] = { false, true };
    const int32_t kMa[] = { 3000, 6000 }, kPerLook[] = { 15, 25, 40 };   // 3, 5 and 8 C a second
    for (const bool lost : kLost) {
        for (const int32_t ma : kMa) {
            const Ramp steady = { 500, 0, 500 }, room = { 300, 0, 300 };
            for (const int32_t perLook : kPerLook) {
                const Ramp up = { 400, perLook, 1600 };
                runaway(350, ma, up, up, lost);
                runaway(350, ma, up, steady, lost);
                runaway(350, ma, room, up, lost);
            }
        }
    }
    // Plugged in with both contacts at 120 C already.
    Rig b(250, 3000);
    assert(b.hold(1200, 1200, 2) == 0u && b.look(1200, 1200) == kEvTrip && b.now() == 0u && b.p.tripped);
    // One of them, with a battery that is hot itself.
    Rig c(950, 3000);
    c.hold(960, 960, 4);
    assert((c.hold(960, 1010, 3) & kEvTrip) != 0u);
    // Once 120 C is an odd reading and nothing more.
    Rig d(300, 3000);
    d.hold(310, 310, 4);
    for (int i = 0; i < 20; ++i) { assert(d.look(1200, 310) == 0u); assert(d.look(310, 310) == 0u); }
    assert(d.now() == 61u);
    // Off, and the plug is changed: the new one has to be read and cool.
    Rig f(350, 3000);
    (void)f.hold(1200, 350, 40);
    assert(f.p.tripped);
    f.l.there = false;
    (void)f.look(0, 0);
    f.l.there = true;
    f.l.ok[0] = false;
    assert(f.hold(0, 350, 3) == 0u && f.p.tripped && f.now() == 0u);
    f.l.ok[0] = true;
    assert(f.hold(350, 350, 3) == kEvBack && !f.p.tripped && f.now() == 61u);
}

// One plug got hot, and one thermistor never answers again. Every later plug would stay without its input.
void testOneContactForGood() {
    for (unsigned dead = 0u; dead < 2u; ++dead) {
        const auto hold = [dead](Rig &r, int32_t other, unsigned n) { return dead == 0u ? r.hold(0, other, n) : r.hold(other, 0, n); };
        const auto next = [&](Rig &r) {
            r.l.there = false;
            (void)hold(r, 0, 1);
            r.l.there = true;
        };
        Rig a(250, 1000);
        a.l.ok[dead] = false;
        assert((hold(a, 600, 3) & kEvTrip) != 0u);
        // The same plug: never.
        assert(hold(a, 250, 40000) == 0u && a.p.tripped);
        // The next one: a minute at 25 C. And 3 A, not 6.1.
        next(a);
        assert(hold(a, 250, 119) == 0u && a.p.tripped && a.now() == 0u);
        assert(hold(a, 250, 3) == kEvBackOne && !a.p.tripped && a.now() == 30u && !fine(a.p, a.l.now));
        assert((hold(a, 250, 100) & kEvTrip) == 0u);
        assert((hold(a, 600, 3) & kEvTrip) != 0u && a.now() == 0u);          // it is still watched
        // Warm, too far above the battery, or not read either: no.
        next(a);
        (void)hold(a, 490, 400);
        assert(a.p.tripped);
        (void)hold(a, 320, 400);
        assert(a.p.tripped);
        a.l.ok[1u - dead] = false;
        (void)hold(a, 250, 400);
        assert(a.p.tripped);
        a.l.ok[1u - dead] = true;
        // A minute without a break: a time in which nobody has looked does not count.
        (void)hold(a, 250, 100);
        (void)hold(a, 490, 1);
        assert(hold(a, 250, 119) == 0u && a.p.tripped);
        assert((dead == 0u ? a.look(0, 250, 300000u) : a.look(250, 0, 300000u)) == 0u && a.p.tripped);
        assert(hold(a, 250, 119) == 0u && hold(a, 250, 1) == kEvBackOne && !a.p.tripped);
        // The unread one reads 100 C and more: that is hot, not unread.
        Rig b(250, 1000);
        (void)b.hold(1200, 1200, 40);
        next(b);
        b.l.ok[0] = b.l.ok[1] = true;
        (void)(dead == 0u ? b.hold(1200, 250, 400) : b.hold(250, 1200, 400));
        assert(b.p.tripped);
    }
}

void testAdapterAndInput() {
    uint8_t n = 0u;
    assert(!adapterHot(n, 57, 3000) && !adapterHot(n, 57, 3000) && adapterHot(n, 57, 3000));
    n = 0u;
    for (int i = 0; i < 9; ++i) assert(!adapterHot(n, -50, 3000) && !adapterHot(n, 68, 8000) && !adapterHot(n, 56, 3000));
    // The input current: a hot socket leaves 1 A of whatever was agreed, also where nothing was; less stays less.
    Plug h = {};
    assert(hotIcl(h, -1) == -1 && hotIcl(h, 3000000) == 3000000 && hotIcl(h, 0) == 0);
    h.tripped = true;
    assert(hotIcl(h, -1) == 1000000 && hotIcl(h, 3000000) == 1000000 && hotIcl(h, 500000) == 500000 && hotIcl(h, 0) == 0);
    // The guard takes the input away.
    opd2515_guard::Guard g = {};
    opd2515_guard::Look l = {};
    l.now = 5000u;
    l.plug = l.plugOff = true;
    l.iclUa = kHotIclUa;
    l.s.up = l.s.tempOk = true;
    l.s.centiC = 3000;
    l.s.socPct = 10u;
    (void)opd2515_guard::guardStep(g, l);
    assert(g.k[opd2515_guard::kInput].want == 0);
    l.plugOff = false;
    (void)opd2515_guard::guardStep(g, l);
    assert(g.k[opd2515_guard::kInput].want == -1);      // on again first
    opd2515_guard::keepSent(g.k[opd2515_guard::kInput], l.now);
    (void)opd2515_guard::keepAnswer(g.k[opd2515_guard::kInput], 0);
    (void)opd2515_guard::guardStep(g, l);
    assert(g.k[opd2515_guard::kInput].want == 1000000);
}

} // namespace

int main() {
    testReading();
    testPins();
    testHot();
    testRise();
    testCurrentDrops();
    testHotAtOnce();
    testBack();
    testInner();
    testUnread();
    testRunaway();
    testOneContactForGood();
    testAdapterAndInput();
    printf("plug_temp_host_test: ALL PASSED\n");
    return 0;
}
