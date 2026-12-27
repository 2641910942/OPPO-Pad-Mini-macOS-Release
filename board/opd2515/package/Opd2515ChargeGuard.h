// SPDX-License-Identifier: BSD-2-Clause-Patent
// What has to hold for the battery whether fast charging is on or not, whoever is awake: how much and how far the charger may charge at this
// temperature, no charging while nobody knows the temperature, the charge limit, and the power-off of a battery that is too hot. It runs in
// the battery driver's own loop (Opd2515Battery.cpp), by the clock. Kernel-free: tests/charge_guard_host_test.cpp compiles the same code.
#ifndef OPD2515_CHARGE_GUARD_H
#define OPD2515_CHARGE_GUARD_H

#include <stdint.h>

#include "Opd2515BatteryWatch.h"
#include "Opd2515FastChgProto.h"
#include "Opd2515PlugTemp.h"

namespace opd2515_guard {

// ---- One setting of the charger's firmware ----
// What it should be, and what the firmware has confirmed. A message can be lost, refused, or forgotten by a firmware that restarts: it is
// sent until it is confirmed.
struct Keep {
    int32_t  want, sent, have;
    bool     used;     // false: nobody has asked for anything, the firmware's own value stays
    bool     known;    // have is confirmed
    uint8_t  tries;
    uint8_t  refused;  // so often in a row has the firmware answered with an error
    bool     skip;     // the next answer is for something said just before (guardRound)
    uint64_t sentAt;   // 0 = not yet
};
// Refused five times it is not a moment's trouble: asked for every five minutes only, and at once after a new value, plug or channel. A stop
// (0: input off, no current, battery not charged) goes on every ten seconds: somebody waits for it, and nothing else keeps a warm battery from
// being charged.
constexpr uint32_t kKeepAgainMs = 2000u, kKeepSlowMs = 10000u, kKeepRefusedMs = 300000u;
constexpr uint8_t  kKeepTries = 5u;

static inline uint64_t stamp(uint64_t now) { return now != 0u ? now : 1u; }   // 0 means never
static inline void keepWant(Keep &k, int32_t v) {
    if (k.used && k.want == v) return;
    k.want = v;
    k.used = true;
    k.tries = k.refused = 0u;
    k.sentAt = 0u;
}
static inline void keepAgain(Keep &k) {   // the confirmation is worth nothing any more
    k.known = false;
    k.tries = k.refused = 0u;
    k.sentAt = 0u;
}
static inline bool keepRefused(const Keep &k) { return k.refused >= kKeepTries; }
static inline bool keepDone(const Keep &k) { return !k.used || (k.known && k.have == k.want); }
static inline uint32_t keepPauseMs(const Keep &k) { return keepRefused(k) && k.want != 0 ? kKeepRefusedMs : k.tries < kKeepTries ? kKeepAgainMs : kKeepSlowMs; }
static inline bool keepDue(const Keep &k, uint64_t now) { return !keepDone(k) && (k.sentAt == 0u || now - k.sentAt >= keepPauseMs(k)); }
static inline void keepSent(Keep &k, uint64_t now) {
    k.sent = k.want;
    k.known = false;
    k.sentAt = stamp(now);
    if (k.tries < 255u) k.tries++;
}
// True: refused so often that it is only asked for now and then from here on.
static inline bool keepAnswer(Keep &k, int32_t res) {
    if (k.skip) { k.skip = false; return false; }
    if (k.sentAt == 0u || k.known) return false;
    if (res != 0) {
        if (k.refused < 255u) k.refused++;
        return k.refused == kKeepTries;
    }
    k.have = k.sent;
    k.known = true;
    k.tries = k.refused = 0u;
    return false;
}

// ---- What was agreed with the charger that is plugged in ----
// The charging thread agrees with it at its own pace, the battery driver sees when VBUS or the charger's type goes away. What was agreed
// before is worth nothing for whatever comes next, also when the thread was busy meanwhile.
struct Supply {
    volatile uint32_t count;   // so often has it gone away
    volatile int32_t  iclUa;   // the input current, -1 = none agreed
};
static inline void supplyGone(Supply &s) {
    (void)__atomic_add_fetch(&s.count, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s.iclUa, -1, __ATOMIC_SEQ_CST);
}
// when: the count at which the thread has begun to agree. False: that charger is gone, no current is agreed.
static inline bool supplyAgree(Supply &s, int32_t ua, uint32_t when) {
    if (ua >= 0 && __atomic_load_n(&s.count, __ATOMIC_SEQ_CST) != when) return false;
    __atomic_store_n(&s.iclUa, ua, __ATOMIC_SEQ_CST);
    if (ua < 0 || __atomic_load_n(&s.count, __ATOMIC_SEQ_CST) == when) return true;
    __atomic_store_n(&s.iclUa, -1, __ATOMIC_SEQ_CST);
    return false;
}
// The thread does not see every change: it sleeps after a session, asks the firmware, waits for a hot battery. It compares two counts.
struct PlugSeen { uint32_t supply, unplugs; };
enum PlugNews : uint8_t { kPlugSame = 0, kPlugAway, kPlugOther };   // Away: the charger was gone for a moment, the plug still in
static inline PlugNews plugNews(const PlugSeen &seen, const PlugSeen &now) {
    return now.unplugs != seen.unplugs ? kPlugOther : now.supply != seen.supply ? kPlugAway : kPlugSame;
}

// ---- The charger after somebody else has had it ----
// A session leaves three things behind when nobody ends it because its kernel has died: the firmware believes that pumps charge the battery
// (property 34), a PD charger stays at the voltage that was agreed last, and the input is off. So in this order: the pumps are over; 5 V, if
// VBUS is higher (a computer or a plain charger is not asked, as in the stock driver); a look at VBUS; and the input last. That one in any
// case: an empty tablet must not stay without it.
constexpr int32_t  kGiveLowMv = 6000;
constexpr uint32_t kGiveWaitMs = 2000u;
// And what the last kernel knew of the USB socket's temperature is gone: little current until it has been read, but not for ever.
constexpr int32_t  kBlindIclUa = 1000000;
constexpr uint32_t kBlindMs = 5000u;
struct GiveBack {
    bool     due;          // the input waits for it, and the charging thread as well
    bool     blind;        // nobody has read the socket yet
    bool     asked;        // 5 V
    bool     left;         // kBlindIclUa is still in the firmware, which keeps a limit over a -1
    uint64_t toldAt, blindAt;   // 0 = not yet
};
enum GiveStep : uint8_t { kGiveNone = 0, kGiveSay, kGiveWait, kGiveNow };

// ---- The guard ----
enum Setting : uint8_t { kVolt = 0, kCurr, kOutput, kInput, kSettings };   // in the order in which they are sent: the limits before the current
static inline uint32_t settingProp(unsigned i) {
    return i == kVolt ? opd2515_fastchg::kPropFvMv : i == kCurr ? opd2515_fastchg::kPropFcc
         : i == kOutput ? opd2515_fastchg::kPropOutputSusp : opd2515_fastchg::kPropIclOrSusp;
}

constexpr uint32_t kTempAgeMs  = 15000u;   // three rounds while a charger is there
constexpr uint32_t kTempLostMs = 30000u;   // so long without a temperature: charging stops
constexpr uint32_t kTempBackMs = 60000u;   // and so long with one until it goes on: a loose contact comes and goes
constexpr uint32_t kKeepRunningPct = 20u;  // below it the charger may still run the tablet, only the battery gets nothing
constexpr int32_t  kHotOffCentiC  = 7000;  // the battery's power-off (OPPO's sys_high_temp_protect 25928.xml; the kernel driver has 72 C)
constexpr int32_t  kHotNearCentiC = 6000;  // from here on it is read every 500 ms
constexpr uint32_t kHotReads = 3u, kHotMs = 1000u;
constexpr int32_t  kOddMa = 100;           // more than this into a battery that is not to be charged
constexpr uint32_t kOddAfterMs = 5000u;
constexpr uint8_t  kOddReads = 3u;

// ---- A plain wall charger ----
// The firmware takes 0.5 A from it until somebody says more, less than the tablet needs with its screen on. The stock driver: 10 W at 5 V, so 2 A
// ("oplus_spec,input-power-mw", oplus_chg_wired.c:655), in steps, and one step back when VBUS gives way (oplus_hal_adsp.c:7990, 8114-8449).
// A charger that falls down gets one step less when it comes back.
constexpr uint16_t kPlainMa[] = {500u, 900u, 1200u, 1500u, 1750u, 2000u};
constexpr uint8_t  kPlainTop = sizeof(kPlainMa) / sizeof(kPlainMa[0]) - 1u;
constexpr uint8_t  kPlainLow = 2u;             // so many readings in a row: a step back
constexpr uint8_t  kPlainHost = 3u;            // so many looks at a computer's port: 0.5 A. A single one is a misreading
constexpr uint32_t kPlainTryMs = 60000u;        // plainTrying
constexpr uint32_t kPlainSettleMs = 200u, kPlainFellMs = 15000u, kPlainForgetMs = 10000u;
struct Plain {
    uint8_t  step, less, low, host;   // less: so many steps fewer than the top
    uint8_t  good;                    // the step at which this charger has kept its voltage: from there again once it is known to be the same
    bool     on;
    bool     alone;                   // nobody says what is plugged in: the charging thread is away, for a sleep for example
    uint64_t raisedAt, goneAt, seen;  // the last step up, the end, the last VBUS reading looked at
    uint64_t tryAt, triedAt;          // direct charging has been tried from here on, and here for the last time
};

struct Guard {
    Keep     k[kSettings];
    Plain    plain;
    bool     plug;
    bool     capped;       // the warm limits' hysteresis
    bool     fvLow;        // the lower end voltage's
    bool     noTemp;       // charging stopped because nobody knows the temperature
    bool     noCurr;       // the firmware still has a 0 for the battery's current, from then or from a battery too hot or too cold, whatever is plugged in now
    bool     fresh;        // the channel has just come up: what the firmware was told before, perhaps by a kernel that has died, is not known
    uint64_t lostAt, backAt;
    uint64_t hotAt;
    uint8_t  hot, odd[kSettings];
    GiveBack back;
    bool     released;     // the input is not switched off in the firmware
    bool     away;         // Look::away of the last round
};
// The channel has come up or gone down: a firmware that has started again knows nothing of what was confirmed, and after a restart of the
// tablet nobody here knows what it was told.
static inline void guardAnew(Guard &g) {
    for (Keep &k : g.k) keepAgain(k);
    g.fresh = true;
    g.back = {};
    g.back.due = g.back.blind = true;
    g.released = false;
}
static inline void inputAnew(Guard &g) {
    keepAgain(g.k[kInput]);
    g.released = false;
}

struct Look {
    uint64_t now;
    bool     plug;         // a charger or a computer
    bool     wall;         // a charger for sure: the full current is asked for, not only a lower one
    bool     pd;           // and one that speaks PD
    bool     host;         // a computer's port. None of these: nobody says
    bool     away;         // VBUS is gone, the plug is still in
    bool     trying;       // direct charging is being tried, or was a moment ago: VBUS may go away because of that
    bool     screenOn;
    bool     session;      // direct charging: the pumps go past the charger, whose input is off
    bool     userOff;      // running from the battery on request
    bool     plugOff;      // the USB socket was too hot
    bool     atLimit;      // the charge limit
    bool     newTemp, newCurr;   // read since the last look
    int32_t  iclUa;        // the input current that was agreed with the charger, -1 = its own
    int32_t  vbusMv;
    uint64_t vbusAt;       // when that was read, 0 = never
    opd2515_watch::BatterySample s;
};

enum Event : uint32_t { kEvNoTemp = 1u, kEvTempBack = 2u, kEvPowerOff = 4u, kEvOdd = 8u };

static inline bool tempKnown(const opd2515_watch::BatterySample &s) {
    return s.up && s.tempOk && s.ageMs[opd2515_watch::kTemp] <= kTempAgeMs;
}

// For the power-off: the battery's temperature, or the hotter reading of two that contradict each other. A hot battery must not get away with
// a second sensor that lags behind.
static inline bool hotKnown(const opd2515_watch::BatterySample &s, int32_t *outCentiC) {
    using namespace opd2515_watch;
    if (tempKnown(s)) { *outCentiC = s.centiC; return true; }
    *outCentiC = s.hotCentiC;
    return s.up && s.hotOk && s.ageMs[kTemp] <= kTempAgeMs && (s.ageMs[kOemTemp] == kNever || s.ageMs[kOemTemp] <= kTempAgeMs);
}

static inline void guardLimits(Guard &g, const Look &l, bool known) {
    if (g.noTemp) {
        keepWant(g.k[kCurr], 0);
        g.noCurr = true;
        return;
    }
    if (!known) return;                    // what was set for the last temperature stays until it is known again or charging stops
    const opd2515_fastchg::BuckThermalLimit lim = opd2515_fastchg::computeBuckThermalLimit(l.s.centiC, l.screenOn, g.capped, g.fvLow);
    const int32_t fccUa = !l.pd && lim.fccUa > opd2515_fastchg::kPlainFccUa ? opd2515_fastchg::kPlainFccUa : lim.fccUa;
    const bool volt = lim.fvLow != g.fvLow;
    g.capped = lim.capped;
    g.fvLow = lim.fvLow;
    if (lim.apply || ((l.wall || g.fresh) && !lim.capped)) {
        keepWant(g.k[kVolt], lim.fvMv);
        keepWant(g.k[kCurr], fccUa);
    } else {
        if (volt && !lim.capped) keepWant(g.k[kVolt], lim.fvMv);    // on a computer's port, too
        // Nothing above gives back a current that was set to 0 without a temperature, or at 53 C before the plug was changed: the one for now. Between 41 and 39 C on the way down the
        // limit of 41 C is still in force.
        if (g.noCurr) {
            const int32_t back = lim.capped ? opd2515_fastchg::computeBuckThermalLimit(4100, l.screenOn, true, true).fccUa : fccUa;
            keepWant(g.k[kCurr], back < fccUa ? back : fccUa);
        }
    }
    if (fccUa == 0) g.noCurr = true;
    else if (g.k[kCurr].used && keepDone(g.k[kCurr]) && g.k[kCurr].have != 0) g.noCurr = false;    // only what the firmware confirmed counts
}

// Is the battery charged although it was confirmed that it is not? Then the firmware has lost the setting.
static inline uint32_t guardOdd(Guard &g, const Look &l) {
    if (!l.newCurr || l.session || !l.plug) return 0u;
    uint32_t ev = 0u;
    for (unsigned i = kCurr; i < kSettings; ++i) {
        Keep &k = g.k[i];
        const int32_t most = (i == kCurr && k.have > 0) ? k.have / 1000 + 500 : kOddMa;
        const bool off = i == kCurr || k.have == 0;
        if (!k.used || !keepDone(k) || !off || l.s.ibatMa <= most || l.now - k.sentAt < kOddAfterMs) { g.odd[i] = 0u; continue; }
        if (++g.odd[i] < kOddReads) continue;
        g.odd[i] = 0u;
        keepAgain(k);
        ev = kEvOdd;
    }
    return ev;
}

// One look at the battery. What is to be sent afterwards: every k[i] with keepDue.
static inline uint32_t guardStep(Guard &g, const Look &l) {
    uint32_t ev = 0u;
    const bool known = tempKnown(l.s);
    // Too hot: three readings over a second. Independent of a charger.
    int32_t hotC = 0;
    const bool hotSeen = hotKnown(l.s, &hotC);
    if (hotSeen && hotC >= kHotOffCentiC) {
        if (l.newTemp) {
            if (g.hot == 0u) g.hotAt = l.now;
            if (g.hot < 255u) g.hot++;
            if (g.hot >= kHotReads && l.now - g.hotAt >= kHotMs) ev |= kEvPowerOff;
        }
    } else if (hotSeen) {
        g.hot = 0u;
    }

    if (l.plug != g.plug) {
        g.plug = l.plug;
        g.capped = g.fvLow = false;
        g.lostAt = 0u;
        for (unsigned i = 0u; i < kSettings; ++i) keepAgain(g.k[i]);
        g.k[kVolt].used = g.k[kCurr].used = false;   // the next plug begins with the firmware's own
    }
    if (!l.plug) {
        g.noTemp = false;
    } else if (!known) {
        g.backAt = 0u;
        if (g.lostAt == 0u) g.lostAt = stamp(l.now);
        if (!g.noTemp && l.now - g.lostAt >= kTempLostMs) { g.noTemp = true; ev |= kEvNoTemp; }
    } else {
        g.lostAt = 0u;
        if (g.noTemp) {
            if (g.backAt == 0u) g.backAt = stamp(l.now);
            if (l.now - g.backAt >= kTempBackMs) { g.noTemp = false; ev |= kEvTempBack; }
        }
    }

    ev |= guardOdd(g, l);
    if (l.plug) guardLimits(g, l, known);
    const bool stop = g.noTemp || l.atLimit;
    if (l.plug || g.k[kOutput].used) keepWant(g.k[kOutput], stop ? 0 : 1);
    const bool runOn = l.s.ageMs[opd2515_watch::kSoc] <= kTempAgeMs && l.s.socPct < kKeepRunningPct;
    const bool inputOff = l.session || l.userOff || l.plugOff || (g.noTemp && !runOn);
    const int32_t icl = l.plug ? l.iclUa : -1;
    // An input that was switched off stays off, whatever current it gets, until the firmware is told -1 (the stock driver's 0xFFFFFFFF,
    // oplus_hal_adsp.c:7862). So that comes first, and the current when it is confirmed.
    Keep &in = g.k[kInput];
    if (inputOff || !l.plug || l.away) g.released = false;
    else if (in.used && in.known && in.have == -1) g.released = true;
    if (inputOff || icl >= 0 || in.used || (l.plug && g.fresh)) keepWant(in, inputOff ? 0 : icl > 0 && !g.released ? -1 : icl);
    if (l.plug && known) g.fresh = false;  // everything has been said once
    return ev;
}

// The input current for a socket that nobody has read yet. read: at least one of its contacts.
static inline int32_t blindIcl(GiveBack &b, bool plug, bool read, int32_t icl, uint64_t now) {
    if (!plug) b.left = false;
    if (!plug) return icl;
    if (b.blind && b.blindAt == 0u) b.blindAt = stamp(now);
    if (b.blind && (read || now - b.blindAt >= kBlindMs)) { b.blind = false; b.left = true; }
    if (!b.blind) return b.left && icl < 0 ? kPlainMa[0] * 1000 : icl;   // it may be a computer's port
    return icl < 0 || icl > kBlindIclUa ? kBlindIclUa : icl;
}

// Direct charging is being tried: what VBUS does now says nothing about the charger. Not for ever: attempts that repeat without an end, or one
// that hangs, count as nothing after a minute. A session that charges is as long as it is, the minute begins with its end.
static inline bool plainTrying(Plain &p, const Look &l, uint64_t now) {
    if (!l.trying) {
        if (now - p.triedAt >= kPlainTryMs) p.tryAt = 0u;
        return false;
    }
    if (p.tryAt == 0u || l.session) p.tryAt = now;
    p.triedAt = now;
    return now - p.tryAt < kPlainTryMs;
}

// The input current for a plain charger.
static inline int32_t plainIcl(Guard &g, const Look &l) {
    Plain &p = g.plain;
    const Keep &in = g.k[kInput];
    const uint64_t now = stamp(l.now);
    const bool trying = plainTrying(p, l, now);
    if (trying) {
        p.low = 0u;
        p.raisedAt = 0u;
    }
    if (!l.plug || l.away) {
        if (!l.plug || !trying) p.good = 0u;
        if (!l.plug) p.tryAt = 0u;
        if (p.on && p.step != 0u && !trying && (l.away || now - p.raisedAt < kPlainFellMs)) p.less = static_cast<uint8_t>(kPlainTop - (p.step - 1u));
        if (p.on || l.away) p.goneAt = now;
        else if (now - p.goneAt >= kPlainForgetMs) p.less = 0u;
        p.on = p.alone = false;
        p.step = p.low = p.host = 0u;
        p.raisedAt = 0u;
        return l.iclUa;
    }
    const bool plain = l.wall && !l.pd;
    if (plain) {
        if (p.on && p.alone) inputAnew(g);      // the plug may have been changed meanwhile, and the firmware has forgotten
        p.on = true;
        p.alone = false;
        p.host = 0u;
    } else if (l.pd) {
        p.on = false;
    } else if (!l.host) {
        p.alone = true;
        p.tryAt = 0u;
    } else if (p.host < kPlainHost) {
        p.host++;
    }
    if (!p.on || l.iclUa >= 0 || l.session || in.want == 0 || p.host >= kPlainHost) {   // without a load VBUS says nothing
        if (!p.on || p.host >= kPlainHost) p.good = 0u;
        p.step = p.low = 0u;
        p.raisedAt = 0u;
        return p.on && l.iclUa < 0 ? kPlainMa[0] * 1000 : l.iclUa;
    }
    if (plain && !l.trying && p.step < p.good) {   // after an attempt somebody has looked again what is plugged in, before `trying` ends
        p.step = p.good;
        p.raisedAt = now;
    }
    const bool done = in.used && in.known && in.have == kPlainMa[p.step] * 1000;
    if (done && l.vbusAt != p.seen && l.vbusAt > in.sentAt + kPlainSettleMs) {
        p.seen = l.vbusAt;
        if (l.vbusMv >= (l.s.vbatMv > 4100 ? 4550 : 4500)) {
            p.low = 0u;
            if (p.good < p.step) p.good = p.step;
            if (plain && !trying && p.step + p.less < kPlainTop) {
                p.step++;
                p.raisedAt = now;
            }
        } else if (p.low < kPlainLow && ++p.low == kPlainLow && p.step != 0u) {
            p.less = static_cast<uint8_t>(kPlainTop - --p.step);
            p.good = p.step;
            p.low = 0u;
            p.raisedAt = 0u;
        }
    }
    return kPlainMa[p.step] * 1000;
}

// By hand (below) without a look at VBUS: both.
template <class Send> static inline void sayPumpsOver(Send send) {
    send(opd2515_fastchg::kPropCpWorkStart, 0);
    send(opd2515_fastchg::kPropFixedPdMv, 5000);
}
// The input by hand of the charging thread, when this driver's own loop hangs. From here on nobody reads the battery or the USB socket: the
// tablet may run from the charger with little current, the battery gets nothing. leaveOff: the socket was hot, or somebody wants it off.
template <class Send> static inline void inputByHand(bool leaveOff, Send send) {
    send(settingProp(kOutput), 0);
    send(settingProp(kCurr), 0);
    if (leaveOff) return;
    send(settingProp(kInput), kBlindIclUa);
    send(settingProp(kInput), -1);              // it was off: guardStep
    send(settingProp(kInput), kBlindIclUa);
}

// After guardStep. send(property, value) puts a message on its way to the firmware; nobody waits for the answers.
template <class Send> static inline GiveStep giveBack(Guard &g, const Look &l, Send send) {
    GiveBack &b = g.back;
    if (!b.due) return kGiveNone;
    // A charger that was away is at 5 V by itself. Asked again at every return, one that answers by going away would never charge the tablet.
    if (!l.plug && b.toldAt != 0u) b.due = false;
    if (!l.plug || l.session) { b.toldAt = 0u; return kGiveNone; }   // a session ends in the same order by itself
    const bool low = l.vbusMv > 0 && l.vbusMv < kGiveLowMv;
    if (b.toldAt == 0u) {
        b.toldAt = stamp(l.now);
        b.asked = !low;
        send(opd2515_fastchg::kPropCpWorkStart, 0);
        if (b.asked) send(opd2515_fastchg::kPropFixedPdMv, 5000);
        return kGiveSay;
    }
    if (!(low && l.vbusAt > b.toldAt) && l.now - b.toldAt < kGiveWaitMs) {
        if (!b.asked && !low && l.vbusMv > 0) {   // the first look was from before the plug
            b.asked = true;
            send(opd2515_fastchg::kPropFixedPdMv, 5000);
        }
        return kGiveWait;
    }
    b.due = false;
    return kGiveNow;
}

// The limits of ordinary charging mean nothing to the pumps and are not touched under them. Without a charger nobody insists. The input comes
// back last; off it goes at once.
static inline bool guardDue(const Guard &g, unsigned i, bool session, uint64_t now) {
    if (i == kInput && g.back.due && g.k[i].want != 0) return false;
    return keepDue(g.k[i], now) && !(session && (i == kVolt || i == kCurr)) && (g.plug || g.k[i].tries < kKeepTries);
}

// One round of the battery driver's loop, with everything that goes to the firmware (Opd2515Battery.cpp; tests/fastchg_worker_host_test.cpp runs
// the same). up: the channel to the firmware is there. said(i): setting i was sent once more. Returns what guardStep says.
template <class Send, class Said>
static inline uint32_t guardRound(Guard &g, Look &l, const opd2515_plug::Plug &p, bool up, GiveStep &give, Send send, Said said) {
    l.plugOff = p.tripped;
    if (g.away && !l.away) inputAnew(g);        // what the firmware was told may be gone with VBUS
    g.away = l.away;
    const int32_t own = plainIcl(g, l), hot = opd2515_plug::hotIcl(p, own);
    // Hot is a reason for less, and the firmware's own (-1) is 0.5 A: a computer's port gets no more than that because it is hot.
    l.iclUa = blindIcl(g.back, l.plug, p.ok[0] || p.ok[1], own < 0 && hot > 0 && !l.wall ? kPlainMa[0] * 1000 : hot, l.now);
    const uint32_t ev = guardStep(g, l);
    give = up ? giveBack(g, l, send) : kGiveNone;
    for (unsigned i = 0u; up && i < kSettings; ++i) {
        if (!guardDue(g, i, l.session, l.now)) continue;
        // While it is still off, so that it does not come back with what the last charger was good for. Nobody waits for this answer.
        if (i == kInput && g.k[i].want == -1 && !g.released && l.plug && l.iclUa > 0) {
            send(settingProp(i), l.iclUa);
            g.k[i].skip = true;
        }
        send(settingProp(i), g.k[i].want);
        keepSent(g.k[i], l.now);
        said(i);
    }
    return ev;
}

// ---- Does the other one still live? ----
// The charging thread takes the charger's input away, this driver's loop gives it back: when one of them hangs meanwhile, the other has to
// notice. Ten seconds without a sign of life. They are counted in the looks of whoever watches, a look counts two seconds at most: a clock
// that has jumped over a sleep is no silence.
constexpr uint32_t kQuietMs = 10000u, kQuietLookMs = 2000u;
struct Quiet {
    uint64_t lookAt;
    uint32_t beat, ms;
    uint32_t most;         // the longest silence so far
    bool     on;
};
// watch: only now it matters. True after ten seconds, and again after every further ten.
static inline bool quietTooLong(Quiet &q, bool watch, uint32_t beat, uint64_t now) {
    const uint64_t gap = now - q.lookAt;
    const bool begins = watch && !q.on;
    q.lookAt = now;
    q.on = watch;
    if (!watch || begins || beat != q.beat) {
        q.beat = beat;
        q.ms = 0u;
        return false;
    }
    q.ms += gap < kQuietLookMs ? static_cast<uint32_t>(gap) : kQuietLookMs;
    if (q.ms > q.most) q.most = q.ms;
    if (q.ms < kQuietMs) return false;
    q.ms = 0u;
    return true;
}

} // namespace opd2515_guard

#endif // OPD2515_CHARGE_GUARD_H
