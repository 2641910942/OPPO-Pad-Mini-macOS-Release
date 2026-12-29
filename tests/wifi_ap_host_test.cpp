// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the access point in board/opd2515/package/Opd2515WifiAp.h.
//
// Expected values: IEEE 802.11-2020 (frame layouts, key message flags, status and reason codes, the PTK vector of its annex),
// tests/wifi_ap_golden.h (a complete handshake from a separate program) and the command layouts of Qualcomm's public
// wmi_unified.h. Frames are written out byte by byte here. Hostile input: every cut-off length, flipped bits, random bytes,
// always in heap buffers of exactly the right size so that AddressSanitizer sees a read past the end.

#include "Opd2515WifiAp.h"
#include "wifi_ap_golden.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace opd2515_ap;
using Bytes = std::vector<uint8_t>;

static const uint8_t kAp[6]  = { 0x02, 0x11, 0x22, 0x33, 0x44, 0xaa };
static const uint8_t kSta[6] = { 0x0a, 0x55, 0x66, 0x77, 0x88, 0x99 };
static const Bytes kStaRsn = { 0x30, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0 };

static Bytes operator+(Bytes a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static Bytes mac(const uint8_t *m) { return Bytes(m, m + 6); }
static Bytes other(uint8_t last) { return { 0x0a, 0x55, 0x66, 0x77, 0x88, last }; }
static Bytes text(const char *s) { return Bytes(s, s + std::strlen(s)); }

static uint32_t word(const uint8_t *p, size_t at) { return p[at] | p[at + 1] << 8 | p[at + 2] << 16 | uint32_t(p[at + 3]) << 24; }

static uint8_t gRandom = 0;
static void countingRandom(void *out, size_t len) {
    for (size_t i = 0; i < len; ++i) static_cast<uint8_t *>(out)[i] = gRandom++;
}

static ApConfig config(uint32_t mhz) {
    ApConfig c = {};
    std::memcpy(c.ssid, "Pad AP", 6);
    c.ssidLen = 6;
    std::memcpy(c.mac, kAp, 6);
    assert(opd2515_wpa2::deriveWpa2Pmk(reinterpret_cast<const uint8_t *>("Golden Pad 8+"), 13, c.ssid, 6, c.pmk));
    c.chan = apChannel(mhz);
    return c;
}

static std::unique_ptr<Core> started(uint32_t mhz = 5745, uint8_t most = 0) {
    std::unique_ptr<Core> k(new Core);
    ApConfig c = config(mhz);
    c.maxClients = most;
    gRandom = 0;
    k->start(c, countingRandom);
    return k;
}

static Bytes mgmt(uint8_t type, const Bytes &da, const Bytes &sa, const Bytes &bssid, const Bytes &body) {
    return Bytes{ type, 0, 0x3a, 0x01 } + da + sa + bssid + Bytes{ 0x10, 0x00 } + body;
}
static Bytes toAp(uint8_t type, const Bytes &sa, const Bytes &body) { return mgmt(type, mac(kAp), sa, mac(kAp), body); }

static Step give(Core &k, const Bytes &f, uint64_t now) {
    std::unique_ptr<uint8_t[]> copy(new uint8_t[f.size()]);
    if (!f.empty()) std::memcpy(copy.get(), f.data(), f.size());
    return k.onMgmt(copy.get(), uint32_t(f.size()), now);
}
static Step giveKey(Core &k, const Bytes &f, uint64_t now) {
    std::unique_ptr<uint8_t[]> copy(new uint8_t[f.size()]);
    if (!f.empty()) std::memcpy(copy.get(), f.data(), f.size());
    return k.onEapol(copy.get(), uint32_t(f.size()), now);
}
static Bytes sent(const Core &k, const Step &s) { return Bytes(k.tx, k.tx + s.txLen); }

static const Bytes kRates5 = { 1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
static const Bytes kWmmInfo = { 221, 7, 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00 };
static Bytes htCap(uint16_t info, uint8_t ampdu, uint8_t m0, uint8_t m1) {
    Bytes b(28, 0);
    b[0] = 45; b[1] = 26; b[2] = uint8_t(info); b[3] = uint8_t(info >> 8); b[4] = ampdu; b[5] = m0; b[6] = m1;
    return b;
}
static Bytes vhtCap(uint32_t info, uint16_t rx, uint16_t tx) {
    return { 191, 12, uint8_t(info), uint8_t(info >> 8), uint8_t(info >> 16), uint8_t(info >> 24),
             uint8_t(rx), uint8_t(rx >> 8), 0, 0, uint8_t(tx), uint8_t(tx >> 8), 0, 0 };
}
static Bytes ssidElem(const char *s) { return Bytes{ 0, uint8_t(std::strlen(s)) } + text(s); }
static Bytes phone() { return htCap(0x01ef, 0x17, 0xff, 0xff) + vhtCap(0x03800030u, 0xfffa, 0xfffa) + kWmmInfo; }
static Bytes assocBody(const Bytes &rsn = kStaRsn, const Bytes &extra = phone(), const char *name = "Pad AP") {
    return Bytes{ 0x31, 0x04, 0x0a, 0x00 } + ssidElem(name) + kRates5 + rsn + extra;
}
static const Bytes kAuthBody = { 0, 0, 1, 0, 0, 0 };

// ---- Key messages of a client, written here from the standard ----
struct Sta {
    Bytes me;
    uint8_t snonce[32], ptk[48];
    explicit Sta(const Bytes &m) : me(m) { for (int i = 0; i < 32; ++i) snonce[i] = uint8_t(0xc3 + 7 * i); }
    Bytes answer(uint16_t info, uint64_t replay, const Bytes &data, bool nonce) const {
        Bytes f = mac(kAp) + me + Bytes{ 0x88, 0x8e, 2, 3, uint8_t((95 + data.size()) >> 8), uint8_t(95 + data.size()), 2,
                                         uint8_t(info >> 8), uint8_t(info), 0, 0 };
        for (int i = 7; i >= 0; --i) f.push_back(uint8_t(replay >> (8 * i)));
        for (int i = 0; i < 32; ++i) f.push_back(nonce ? snonce[i] : 0);
        f.insert(f.end(), 16 + 8 + 8 + 16, 0);
        f.push_back(uint8_t(data.size() >> 8)); f.push_back(uint8_t(data.size()));
        f = f + data;
        uint8_t mic[20];
        opd2515_wpa2::hmacSha1(ptk, 16, f.data() + 14, f.size() - 14, nullptr, 0, mic);
        std::memcpy(&f[14 + 81], mic, 16);
        return f;
    }
    void learn(const Core &k, const Bytes &m1) { opd2515_wpa2::deriveWpa2Ptk(k.cfg.pmk, kAp, me.data(), &m1[31], snonce, ptk); }
    static uint64_t replay(const Bytes &f) { uint64_t v = 0; for (int i = 0; i < 8; ++i) v = v << 8 | f[23 + i]; return v; }
};

static void associate(Core &k, const Bytes &who, uint64_t now, uint8_t type = 0x00) {
    Step s = give(k, toAp(0xb0, who, kAuthBody), now);
    assert(s.sendMgmt && !s.addPeer && !s.dropPeer);
    Bytes body = assocBody();
    if (type == 0x20) body.insert(body.begin() + 4, kAp, kAp + 6);
    s = give(k, toAp(type, who, body), now);
    assert(s.addPeer && !s.sendMgmt && s.who < kMaxClients && std::memcmp(s.mac, who.data(), 6) == 0);
    s = k.peerReady(s.who, true, now);
    assert(s.sendMgmt && k.tx[0] == (type == 0x20 ? 0x30 : 0x10));
}
static uint32_t join(Core &k, Sta &sta, uint64_t now) {
    associate(k, sta.me, now);
    Step s = k.tick(now);
    assert(s.sendEapol);
    const Bytes m1 = sent(k, s);
    sta.learn(k, m1);
    s = giveKey(k, sta.answer(0x010a, Sta::replay(m1), kStaRsn, true), now);
    assert(!s.any());
    s = k.tick(now);
    assert(s.sendEapol && s.txLen > 113);
    s = giveKey(k, sta.answer(0x030a, Sta::replay(sent(k, s)), {}, false), now);
    assert(s.installPtk && std::memcmp(k.clients[s.who].ptk, sta.ptk, 48) == 0);
    return s.who;
}

static void testVectors() {
    static const uint8_t pmk[32] = { 0x0d, 0xc0, 0xd6, 0xeb, 0x90, 0x55, 0x5e, 0xd6, 0x41, 0x97, 0x56, 0xb9, 0xa1, 0x5e, 0xc3, 0xe3,
                                     0x20, 0x9b, 0x63, 0xdf, 0x70, 0x7d, 0xd5, 0x08, 0xd1, 0x45, 0x81, 0xf8, 0x98, 0x27, 0x21, 0xaf };
    static const uint8_t aa[6] = { 0xa0, 0xa1, 0xa1, 0xa3, 0xa4, 0xa5 }, spa[6] = { 0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5 };
    static const uint8_t an[32] = { 0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5,
                                    0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05 };
    static const uint8_t sn[32] = { 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xd0, 0xd1, 0xd2, 0xd3, 0xd4, 0xd5,
                                    0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf, 0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5 };
    static const uint8_t tk[16] = { 0xb2, 0x36, 0x0c, 0x79, 0xe9, 0x71, 0x0f, 0xdd, 0x58, 0xbe, 0xa9, 0x3d, 0xea, 0xf0, 0x65, 0x99 };
    uint8_t ptk[48];
    opd2515_wpa2::deriveWpa2Ptk(pmk, aa, spa, an, sn, ptk);
    assert(std::memcmp(ptk + 32, tk, 16) == 0);
    assert(std::memcmp(config(5745).pmk, kGoldPmk, 32) == 0);
}

static void testChannels() {
    assert(apChannel(2412).number == 1 && apChannel(2472).number == 13 && apChannel(2437).why == kChanOk);
    assert(apChannel(2437).centre80 == 0 && apChannel(2437).secondary == 0);
    for (uint32_t bad : { 0u, 2407u, 2413u, 2477u, 2484u, 5000u, 5160u, 5190u, 5210u, 5340u, 5480u, 5740u, 5755u, 5845u, 5955u })
        assert(apChannel(bad).why == kChanUnknown);
    for (uint32_t mhz = 5260; mhz <= 5320; mhz += 20) assert(apChannel(mhz).why == kChanRadar);
    for (uint32_t mhz = 5500; mhz <= 5720; mhz += 20) assert(apChannel(mhz).why == kChanRadar);
    const struct { uint32_t mhz; uint8_t n; uint16_t c80; uint8_t sec; } t[] = {
        { 5180, 36, 5210, 1 }, { 5200, 40, 5210, 3 }, { 5220, 44, 5210, 1 }, { 5240, 48, 5210, 3 },
        { 5745, 149, 5775, 1 }, { 5765, 153, 5775, 3 }, { 5785, 157, 5775, 1 }, { 5805, 161, 5775, 3 }, { 5825, 165, 0, 0 } };
    for (const auto &x : t) {
        const ApChannel c = apChannel(x.mhz);
        assert(c.why == kChanOk && c.number == x.n && c.mhz == x.mhz && c.centre80 == x.c80 && c.secondary == x.sec);
    }
    // The rules that the tablet's firmware sent for the United States (console log of 2026-12-27)
    const RegRules none = {}, us = { { { 2402, 2472, 40, 0 }, { 5170, 5250, 80, 0 }, { 5250, 5330, 80, 8 }, { 5490, 5710, 160, 8 }, { 5735, 5835, 80, 0 } }, 5 };
    for (const RegRules &r : { none, us }) {
        assert(pickChannel(true, 5220, 2412, r).mhz == 5220 && pickChannel(false, 5220, 2412, r).mhz == 2412);
        assert(pickChannel(true, 5745, 0, r).why == kChanOk && pickChannel(true, 5260, 2412, r).why == kChanRadar);
        assert(!mustLeave(true, true, 5220, apChannel(5220), r) && mustLeave(true, true, 5260, apChannel(5220), r));
        assert(!mustLeave(true, false, 5260, apChannel(5220), r) && !mustLeave(true, false, 0, apChannel(5745), r));   // the connection was lost: it stays
        assert(mustLeave(false, true, 5220, apChannel(5220), r) && mustLeave(false, false, 0, apChannel(5745), r));
    }
    assert(pickChannel(false, 0, 0, us).mhz == 5745 && pickChannel(false, 0, 0, none).mhz == 5180);
    for (uint32_t mhz = 2400; mhz < 6000; ++mhz) {
        const bool any = apChannel(mhz).why == kChanOk, low = mhz <= 2462, middle = mhz >= 5180 && mhz <= 5240;
        assert((allowedChannel(mhz, none).why == kChanOk) == (any && (low || middle)));
        assert((allowedChannel(mhz, us).why == kChanOk) == (any && (low || middle || mhz >= 5745)));
        assert(allowedChannel(mhz, us).why != kChanOk || allowedChannel(mhz, us).centre80 == apChannel(mhz).centre80);
    }
    assert(allowedChannel(2467, us).why == kChanForbidden && pickChannel(true, 2467, 0, us).why == kChanForbidden && pickChannel(true, 2467, 0, none).why == kChanOk);
    // Each condition alone forbids it: only answer, radar, indoors
    for (uint16_t condition : { 0x2, 0x8, 0x200 }) {
        RegRules r = us;
        r.rule[4].conditions = condition;
        assert(allowedChannel(5745, r).why == kChanForbidden && pickChannel(true, 5745, 0, r).why == kChanForbidden && pickChannel(false, 0, 0, r).mhz == 5180);
        assert(mustLeave(true, false, 0, apChannel(5745), r) && mustLeave(true, true, 5745, apChannel(5745), r) && !mustLeave(true, false, 0, apChannel(5180), r));
        r.rule[1].conditions = condition;
        assert(pickChannel(false, 0, 0, r).mhz == 2437 && pickChannel(false, 0, 0, r).why == kChanOk);
        r.rule[0].conditions = condition;
        assert(pickChannel(false, 0, 0, r).why == kChanForbidden);
    }
    // 80 MHz only where one rule covers all of it and allows it; otherwise 20 MHz
    RegRules narrow = us;
    narrow.rule[1].widestMhz = 40;
    narrow.rule[4].lastMhz = 5795;
    assert(allowedChannel(5180, narrow).why == kChanOk && allowedChannel(5180, narrow).centre80 == 0 && allowedChannel(5180, narrow).secondary == 0);
    assert(allowedChannel(5785, narrow).why == kChanOk && allowedChannel(5785, narrow).centre80 == 0 && allowedChannel(5805, narrow).why == kChanForbidden);
    assert(mustLeave(true, false, 0, apChannel(5180), narrow) && !mustLeave(true, false, 0, allowedChannel(5180, narrow), narrow));
}

// A start that fails is tried three times. After a restart of the Wi-Fi processor there is none, whatever the hotspot was doing, or it could be
// the reason for the next one; what is asked for afterwards counts again.
static void testWish() {
    Wish w = {};
    assert(!w.want && !w.lost());
    w.ask(true);
    assert(w.want && w.nextMs == 0);
    w.failed(1000);
    assert(w.want && w.nextMs == 6000 && w.failures == 1);
    assert(w.lost() && !w.want && !w.lost());                    // in the middle of its tries
    w.ask(true);
    assert(w.want && w.failures == 0 && w.nextMs == 0);
    w.failed(1000);
    w.failed(7000);
    assert(w.want);
    w.failed(13000);
    assert(!w.want && w.failures == 3 && !w.lost());
}

// AirDrop and the hotspot want different channels.
static void testAirDrop() {
    AwdlDebt d = {};
    assert(!d.back(false, false));                               // never in the way
    assert(!d.mustStop(false, 5745, 5180) && !d.mustStop(true, 5180, 5180) && !d.back(false, false));
    assert(!d.refuses(false, 5745, 5180) && !d.refuses(true, 5180, 5180) && !d.back(false, false));
    for (int put = 0; put < 2; ++put) {                          // it was running; it was asked for meanwhile
        assert(put ? d.refuses(true, 5745, 5180) : d.mustStop(true, 5745, 5180));
        assert(!d.back(true, false) && !d.back(true, true) && !d.back(false, true));
        assert(d.back(false, false) && !d.back(false, false));   // once
        assert(put ? d.refuses(true, 5745, 5180) : d.mustStop(true, 5745, 5180));
        d.stopped();                                             // switched off meanwhile
        assert(!d.back(false, false));
    }
}

static void testConfig() {
    assert(!nameOk(0) && nameOk(1) && nameOk(32) && !nameOk(33));
    const Bytes long64(64, 'a');
    const char *p = reinterpret_cast<const char *>(long64.data());
    assert(!passOk(p, 7) && passOk(p, 8) && passOk(p, 63) && !passOk(p, 64) && !passOk(nullptr, 8));
    assert(passOk(" ~~~~~~ ", 8) && !passOk("abc\tdefg", 8) && !passOk("abc\x7f""defg", 8) && !passOk("abc\xc3\xa4" "defg", 8));
    const uint8_t sta[6] = { 0x3c, 1, 2, 3, 4, 5 };
    uint8_t awdl[6] = { 0x3e, 1, 2, 3, 4, 5 }, out[6];
    apMac(sta, awdl, out);
    assert((out[0] & 3) == 2 && std::memcmp(out, sta, 6) && std::memcmp(out, awdl, 6) && std::memcmp(out + 1, sta + 1, 5) == 0);
    awdl[0] = 0x00;
    apMac(sta, awdl, out);
    assert(out[0] == 0x3e);
    uint8_t next[6];
    apMac(out, awdl, next);   // a station that already has a local address
    assert((next[0] & 3) == 2 && std::memcmp(out, next, 6));
}

static const Bytes kApRsn = { 0x30, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0x0c, 0 };
static const Bytes kWmmParam = { 221, 24, 0x00, 0x50, 0xf2, 2, 1, 1, 0, 0, 0x03, 0xa4, 0, 0, 0x27, 0xa4, 0, 0,
                                 0x42, 0x43, 0x5e, 0, 0x62, 0x32, 0x2f, 0 };
static Bytes htOp(uint8_t chan, uint8_t second) { Bytes b(24, 0); b[0] = 61; b[1] = 22; b[2] = chan; b[3] = second; return b; }

static void testBeacon() {
    uint8_t buf[512];
    uint32_t tim = 0;
    const Bytes all(6, 0xff);
    const Bytes vht = { 191, 12, 0xb0, 0x01, 0x80, 0x31, 0xfa, 0xff, 0x0c, 0x03, 0xfa, 0xff, 0x0c, 0x03, 192, 5, 1, 155, 0, 0xfc, 0xff };
    const Bytes head5 = Bytes(8, 0) + Bytes{ 100, 0, 0x11, 0x00 } + ssidElem("Pad AP") + kRates5;
    const Bytes tail5 = kApRsn + htCap(0x01ef, 0x13, 0xff, 0xff) + htOp(157, 0x05) + vht + kWmmParam;
    Bytes want = Bytes{ 0x80, 0, 0, 0 } + all + mac(kAp) + mac(kAp) + Bytes{ 0, 0 } + head5;
    const uint32_t timAt = uint32_t(want.size());
    want = want + Bytes{ 5, 4, 0, 2, 0, 0 } + tail5;
    const ApConfig c5 = config(5785);
    uint32_t n = buildBss(buf, sizeof(buf), c5, nullptr, &tim);
    assert(Bytes(buf, buf + n) == want && tim == timAt);
    want = Bytes{ 0x50, 0, 0, 0 } + mac(kSta) + mac(kAp) + mac(kAp) + Bytes{ 0, 0 } + head5 + tail5;
    n = buildBss(buf, sizeof(buf), c5, kSta, &tim);
    assert(Bytes(buf, buf + n) == want && tim == 0);

    want = Bytes{ 0x80, 0, 0, 0 } + all + mac(kAp) + mac(kAp) + Bytes(10, 0) + Bytes{ 100, 0, 0x31, 0x04 } + ssidElem("Pad AP") +
           Bytes{ 1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 3, 1, 6, 5, 4, 0, 2, 0, 0, 42, 1, 0, 50, 4, 0x30, 0x48, 0x60, 0x6c } +
           kApRsn + htCap(0x01ad, 0x1b, 0xff, 0xff) + htOp(6, 0) + kWmmParam;
    n = buildBss(buf, sizeof(buf), config(2437), nullptr, &tim);
    assert(Bytes(buf, buf + n) == want);
    assert(want[tim] == 5 && want[tim + 1] == 4);
    // Channel 165 has no 80 MHz block
    n = buildBss(buf, sizeof(buf), config(5825), nullptr, &tim);
    assert(n == 24 + 12 + 8 + 10 + 6 + 22 + 28 + 24 + 26);
    // The longest name, and buffers that are too small
    ApConfig big = c5;
    big.ssidLen = 32;
    n = buildBss(buf, sizeof(buf), big, nullptr, &tim);
    assert(n && n <= kTxMax);
    for (uint32_t cap = 0; cap < n; ++cap) {
        std::unique_ptr<uint8_t[]> small(new uint8_t[cap]);
        assert(buildBss(small.get(), cap, big, nullptr, &tim) == 0);
    }
}

static void testRsnRules() {
    auto status = [](const Bytes &e) {
        std::unique_ptr<uint8_t[]> copy(new uint8_t[e.size() - 2]);
        std::memcpy(copy.get(), e.data() + 2, e.size() - 2);
        return checkClientRsn(copy.get(), uint32_t(e.size() - 2));
    };
    auto with = [](size_t at, uint8_t v) { Bytes e = kStaRsn; e[at] = v; return e; };
    assert(status(kStaRsn) == 0);
    assert(status(with(2, 2)) == 44);           // version
    assert(status(with(7, 2)) == 41);           // TKIP for the group
    assert(status(with(13, 2)) == 42);          // TKIP for us
    assert(status(with(8, 2)) == 42);           // two pairwise ciphers
    assert(status(with(19, 8)) == 43);          // SAE
    assert(status(with(17, 0x10)) == 43);       // another vendor's
    assert(status(with(14, 2)) == 43);
    assert(status(with(20, 0x80)) == 0);        // could protect management frames
    assert(status(with(20, 0xc0)) == 31);       // insists on it
    for (size_t len = 2; len < 20; ++len) assert(status(Bytes(kStaRsn.begin(), kStaRsn.begin() + len)) == 40);
    assert(status(Bytes(kStaRsn.begin(), kStaRsn.begin() + 20)) == 0);   // the capabilities are optional
}

static uint16_t assocStatus(const Bytes &body, bool again, ClientCaps *caps, uint32_t mhz = 5745) {
    std::unique_ptr<uint8_t[]> copy(new uint8_t[body.size()]);
    if (!body.empty()) std::memcpy(copy.get(), body.data(), body.size());
    bool cut = false;
    return readAssoc(copy.get(), uint32_t(body.size()), again, config(mhz), caps, &cut);
}

static void testAssocRequest() {
    ClientCaps k;
    assert(assocStatus(assocBody(), false, &k) == 0);
    assert(k.info == 0x0431 && k.listen == 10 && k.numRates == 8 && k.qos && k.ht && k.vht);
    assert(k.htInfo == 0x01ef && k.ampdu == 0x17 && k.htMcs[0] == 0xff && k.htMcs[1] == 0xff && k.vhtInfo == 0x03800030u);
    assert(k.rsnLen == 22 && std::memcmp(k.rsn, kStaRsn.data(), 22) == 0);
    Bytes re = assocBody();
    re.insert(re.begin() + 4, kAp, kAp + 6);
    assert(assocStatus(re, true, &k) == 0 && k.ht);
    assert(assocStatus(assocBody(kStaRsn, phone(), "Pad AQ"), false, &k) == 1);
    assert(assocStatus(assocBody(kStaRsn, phone(), "Pad A"), false, &k) == 1);
    assert(assocStatus(assocBody({}), false, &k) == 40);
    Bytes sae = kStaRsn;
    sae[19] = 8;
    assert(assocStatus(assocBody(sae), false, &k) == 43);
    // Rates: 6, 12 and 24 Mbit/s are a must here
    assert(assocStatus(Bytes{ 0x31, 4, 10, 0 } + ssidElem("Pad AP") + Bytes{ 1, 2, 0x0c, 0x18 } + kStaRsn, false, &k) == 18);
    assert(assocStatus(Bytes{ 0x31, 4, 10, 0 } + ssidElem("Pad AP") + Bytes{ 1, 2, 0x0c, 0x18, 50, 2, 0x30, 0x0c } + kStaRsn, false, &k) == 0);
    assert(k.numRates == 3 && k.rates[0] == 0x8c && k.rates[1] == 0x98 && k.rates[2] == 0xb0 && !k.ht && !k.vht && !k.qos);
    // Without QoS no 802.11n; without a usable first stream neither; no 802.11ac outside an 80 MHz channel
    assert(assocStatus(assocBody(kStaRsn, htCap(0x01ef, 0x17, 0xff, 0xff)), false, &k) == 0 && !k.ht);
    assert(assocStatus(assocBody(kStaRsn, htCap(0x01ef, 0x17, 0, 0) + kWmmInfo), false, &k) == 0 && !k.ht && k.qos);
    assert(assocStatus(assocBody(), false, &k, 5825) == 0 && k.ht && !k.vht);
    assert(assocStatus(assocBody(kStaRsn, htCap(0x01ef, 0x17, 0xff, 0xff) + vhtCap(0, 0xffff, 0xfffa) + kWmmInfo), false, &k) == 0 && !k.vht);
    // Cut off anywhere: no crash, and accepted only once name, rates and RSN are complete
    const Bytes whole = assocBody();
    const size_t need = 4 + 8 + 10 + 22;
    for (size_t len = 0; len <= whole.size(); ++len) {
        const uint16_t st = assocStatus(Bytes(whole.begin(), whole.begin() + long(len)), false, &k);
        assert((st == 0) == (len >= need));
    }
    // Capabilities shorter than the standard's do not count
    assert(assocStatus(assocBody(kStaRsn, kWmmInfo + Bytes{ 45, 2, 0xef, 0x01 }), false, &k) == 0 && !k.ht);
    assert(assocStatus(assocBody(kStaRsn, htCap(0x01ef, 0x17, 0xff, 0xff) + kWmmInfo + Bytes{ 191, 4, 0, 0, 0, 0 }), false, &k) == 0 && k.ht && !k.vht);
    // An RSN element that would not fit into our copy
    Bytes huge = kStaRsn;
    huge[1] = 80;
    huge.resize(82, 0);
    assert(assocStatus(assocBody(huge), false, &k) == 40);
}

static void testGoldenHandshake() {
    std::unique_ptr<Core> k = started(5785);
    Step s = give(*k, toAp(0xb0, mac(kSta), kAuthBody), 1000);
    assert(sent(*k, s) == (Bytes{ 0xb0, 0, 0, 0 } + mac(kSta) + mac(kAp) + mac(kAp) + Bytes{ 0, 0, 0, 0, 2, 0, 0, 0 }));
    s = give(*k, toAp(0x00, mac(kSta), assocBody()), 1010);
    assert(s.addPeer && !s.dropPeer && !s.sendMgmt && s.who == 0);
    assert(!k->tick(1010).any());               // waits for the firmware
    s = k->peerReady(0, true, 1020);
    const Bytes resp = sent(*k, s);
    assert(Bytes(resp.begin(), resp.begin() + 40) ==
           (Bytes{ 0x10, 0, 0, 0 } + mac(kSta) + mac(kAp) + mac(kAp) + Bytes{ 0, 0, 0x11, 0, 0, 0, 0x01, 0xc0 } + kRates5));
    assert(Bytes(resp.begin() + 40, resp.begin() + 68) == htCap(0x01ef, 0x13, 0xff, 0xff));
    assert(Bytes(resp.end() - 26, resp.end()) == kWmmParam);

    s = k->tick(1020);
    assert(s.sendEapol && sent(*k, s) == Bytes(kGoldM1, kGoldM1 + sizeof(kGoldM1)));
    assert(!k->tick(1119).any());
    assert(!giveKey(*k, Bytes(kGoldM2, kGoldM2 + sizeof(kGoldM2)), 1030).any());
    assert(std::memcmp(k->clients[0].ptk, kGoldPtk, 48) == 0);
    s = k->tick(1030);
    assert(s.sendEapol && sent(*k, s) == Bytes(kGoldM3, kGoldM3 + sizeof(kGoldM3)));
    s = giveKey(*k, Bytes(kGoldM4, kGoldM4 + sizeof(kGoldM4)), 1040);
    assert(s.installPtk && !s.installGtk && s.who == 0 && k->clients[0].state == kUp && k->stats.joined == 1);
    // The same message again must not install the key again
    assert(!giveKey(*k, Bytes(kGoldM4, kGoldM4 + sizeof(kGoldM4)), 1041).any() && k->stats.eapolState == 1);
    assert(!k->tick(100000).any());

    // The group key changes
    k->rekeyWanted = true;
    s = k->tick(2000);
    assert(s.sendEapol && sent(*k, s) == Bytes(kGoldG1, kGoldG1 + sizeof(kGoldG1)));
    assert(!k->tick(2001).any() && k->gtkIdx == 1);
    assert(!giveKey(*k, Bytes(kGoldG2, kGoldG2 + sizeof(kGoldG2)), 2002).any());
    s = k->tick(2002);
    assert(!giveKey(*k, Bytes(kGoldG2, kGoldG2 + sizeof(kGoldG2)), 2002).any() && k->stats.eapolState == 2);
    assert(s.installGtk && k->gtkIdx == 2 && k->gtk[0] == 48 && k->gtk[15] == 63 && k->stats.rekeys == 1);
    assert(!k->tick(3000).any());
}

// The driver's own client code (the station side) accepts what this access point sends
static void testLoopback() {
    std::unique_ptr<Core> k = started(5745);
    opd2515_wpa2::Wpa2Session sta = {};
    associate(*k, mac(kSta), 0);
    Step s = k->tick(0);
    uint8_t snonce[32];
    std::memset(snonce, 0x5a, 32);
    opd2515_wpa2::wpa2InitSession(&sta, kSta, kAp, k->cfg.pmk, snonce);
    uint8_t reply[512], scratch[512];
    opd2515_wpa2::EapolAction a = opd2515_wpa2::wpa2ProcessEapol(&sta, k->tx, s.txLen, reply, sizeof(reply), scratch);
    assert(a.replyLen);
    // It answers with the RSN element it associated with, not with kStaRsn: take it over for this test
    k->clients[0].caps.rsnLen = uint8_t(reply[113 + 1] + 2);
    std::memcpy(k->clients[0].caps.rsn, reply + 113, k->clients[0].caps.rsnLen);
    assert(!giveKey(*k, Bytes(reply, reply + a.replyLen), 1).any() && k->clients[0].state == kWaitM4);
    s = k->tick(1);
    a = opd2515_wpa2::wpa2ProcessEapol(&sta, k->tx, s.txLen, reply, sizeof(reply), scratch);
    assert(a.replyLen && a.installPtk && a.installGtk);
    assert(std::memcmp(sta.gtk, k->gtk, 16) == 0 && sta.gtkKeyIdx == 1);
    s = giveKey(*k, Bytes(reply, reply + a.replyLen), 2);
    assert(s.installPtk && std::memcmp(k->clients[0].ptk + 32, sta.ptk + 32, 16) == 0);
}

static void testKeyChecks() {
    std::unique_ptr<Core> k = started();
    Sta a(other(1));
    associate(*k, a.me, 0);
    const Bytes m1 = sent(*k, k->tick(0));
    a.learn(*k, m1);
    const Bytes good = a.answer(0x010a, 1, kStaRsn, true);
    // Nothing but the complete, untouched message works
    for (size_t len = 0; len < good.size(); ++len) {
        assert(!giveKey(*k, Bytes(good.begin(), good.begin() + long(len)), 0).any());
        assert(k->clients[0].state == kWaitM2);
    }
    assert(k->stats.eapolMalformed == good.size());
    for (size_t bit = 14 * 8; bit < good.size() * 8; ++bit) {
        Bytes bad = good;
        bad[bit / 8] = uint8_t(bad[bit / 8] ^ (1u << (bit % 8)));
        assert(!giveKey(*k, bad, 0).any() && k->clients[0].state == kWaitM2);
    }
    ApStats before = k->stats;
    giveKey(*k, a.answer(0x010a, 0, kStaRsn, true), 0);
    giveKey(*k, a.answer(0x010a, 2, kStaRsn, true), 0);
    assert(k->stats.eapolReplay == before.eapolReplay + 2);
    giveKey(*k, a.answer(0x030a, 1, {}, false), 0);               // message 4 out of turn
    giveKey(*k, a.answer(0x0302, 1, {}, false), 0);               // group answer out of turn
    assert(k->stats.eapolState == before.eapolState + 2);
    giveKey(*k, a.answer(0x018a, 1, kStaRsn, true), 0);           // asks for an acknowledgement
    giveKey(*k, a.answer(0x050a, 1, kStaRsn, true), 0);           // error
    giveKey(*k, a.answer(0x090a, 1, kStaRsn, true), 0);           // request
    giveKey(*k, a.answer(0x0109, 1, kStaRsn, true), 0);           // TKIP key descriptor
    assert(k->stats.eapolOther == before.eapolOther + 4);
    Bytes start = good;
    start[15] = 1;                                                // EAPOL-Start
    giveKey(*k, start, 0);
    assert(k->stats.eapolOther == before.eapolOther + 5);
    Bytes stranger = good;
    stranger[11] ^= 0x40;
    giveKey(*k, stranger, 0);
    Bytes notUs = good;
    notUs[5] ^= 1;
    giveKey(*k, notUs, 0);
    assert(k->stats.eapolStranger == before.eapolStranger + 2);
    Sta wrong(a.me);
    ApConfig otherPass = k->cfg;
    otherPass.pmk[0] ^= 1;
    opd2515_wpa2::deriveWpa2Ptk(otherPass.pmk, kAp, a.me.data(), &m1[31], wrong.snonce, wrong.ptk);
    giveKey(*k, wrong.answer(0x010a, 1, kStaRsn, true), 0);
    assert(k->stats.eapolMic == before.eapolMic + 1 && k->clients[0].state == kWaitM2);
    Bytes lies = a.answer(0x010a, 1, kStaRsn, true);              // more key data than there are, with a good check sum
    lies[14 + 98] = 100;
    std::memset(&lies[14 + 81], 0, 16);
    uint8_t mic[20];
    opd2515_wpa2::hmacSha1(a.ptk, 16, lies.data() + 14, lies.size() - 14, nullptr, 0, mic);
    std::memcpy(&lies[14 + 81], mic, 16);
    before = k->stats;
    assert(!giveKey(*k, lies, 0).any() && k->stats.eapolMalformed == before.eapolMalformed + 1 && k->clients[0].state == kWaitM2);
    // Message 2 with a good check sum and more key data than we have room for: from one byte too much on. As long as it fits, it is read.
    const Bytes filler = Bytes{ 0xdd, 255 } + Bytes(255, 7) + Bytes{ 0xdd, 132 } + Bytes(132, 7);
    for (size_t more : { size_t(1), size_t(2), size_t(487) }) {
        before = k->stats;
        assert(!giveKey(*k, a.answer(0x010a, 1, kStaRsn + filler + Bytes(more, 0), true), 0).any());
        assert(k->stats.eapolMalformed == before.eapolMalformed + 1 && k->clients[0].state == kWaitM2);
    }
    {
        std::unique_ptr<Core> q = started();
        associate(*q, a.me, 0);
        a.learn(*q, sent(*q, q->tick(0)));
        assert(!giveKey(*q, a.answer(0x010a, 1, kStaRsn + filler, true), 0).any() && q->clients[0].state == kWaitM4);
        a.learn(*k, m1);
    }
    // The answer to an earlier copy of message 1 still counts
    assert(k->tick(100).sendEapol && k->clients[0].replay == 2);
    assert(!giveKey(*k, good, 101).any() && k->clients[0].state == kWaitM4);
    // Message 4 with a wrong check sum
    Step s = k->tick(101);
    Bytes m4 = a.answer(0x030a, Sta::replay(sent(*k, s)), {}, false);
    m4[14 + 81] ^= 1;
    assert(!giveKey(*k, m4, 102).any() && k->clients[0].state == kWaitM4);
    // A different RSN element in message 2 than in the association request
    std::unique_ptr<Core> q = started();
    associate(*q, a.me, 0);
    a.learn(*q, sent(*q, q->tick(0)));
    Bytes rsn = kStaRsn;
    rsn[20] = 0x80;
    s = giveKey(*q, a.answer(0x010a, 1, rsn, true), 0);
    assert(s.sendMgmt && s.dropPeer && q->tx[0] == 0xc0 && q->tx[24] == 17 && q->clients[0].state == kFree && q->stats.eapolElement == 1);
    associate(*q, a.me, 0);
    a.learn(*q, sent(*q, q->tick(0)));
    s = giveKey(*q, a.answer(0x010a, 1, { 0xdd, 1, 0 }, true), 0);
    assert(s.dropPeer && q->stats.eapolElement == 2);
    // No key material stays behind
    const Client none = {};
    assert(std::memcmp(&q->clients[0], &none, sizeof(none)) == 0);
    q->stop();
    const uint8_t zero[32] = {};
    assert(!std::memcmp(q->cfg.pmk, zero, 32) && !std::memcmp(q->gtk, zero, 16) && q->stats.eapolElement == 2 && !q->tick(1u << 30).any());
}

static void testTimers() {
    std::unique_ptr<Core> k = started();
    give(*k, toAp(0xb0, other(1), kAuthBody), 1000);
    assert(!k->tick(5999).any());
    Step s = k->tick(6000);
    assert(s.sendMgmt && !s.dropPeer && k->tx[0] == 0xc0 && k->tx[24] == 2 && k->count(kAuthed) == 0 && k->stats.expired == 1);
    // Message 1: at once, after 100 ms, then every second; four times in all
    associate(*k, other(1), 10000);
    const uint64_t at[4] = { 10000, 10100, 11100, 12100 };
    for (int i = 0; i < 4; ++i) {
        if (i) assert(!k->tick(at[i] - 1).any());
        s = k->tick(at[i]);
        assert(s.sendEapol && Sta::replay(sent(*k, s)) == uint64_t(i + 1) && !k->tick(at[i]).any());
    }
    assert(!k->tick(13099).any());
    s = k->tick(13100);
    assert(s.sendMgmt && s.dropPeer && k->tx[24] == 15 && k->stats.keyTimeouts == 1 && k->count(kAuthed) == 0);
    // Group key: four times one second
    Sta a(other(1)), b(other(2));
    join(*k, a, 20000);
    while (k->tick(20000).any()) {}
    join(*k, b, 20000);
    while (k->tick(20000).any()) {}
    k->rekeyWanted = true;
    int sentKeys = 0;
    for (uint64_t t = 21000; t < 25000; ++t) {
        while ((s = k->tick(t)).any()) {
            assert(s.sendEapol && !s.sendMgmt && !s.installGtk);
            sentKeys++;
        }
    }
    assert(sentKeys == 8);
    s = k->tick(25000);
    assert(s.sendMgmt && s.dropPeer && k->tx[24] == 16 && k->stats.groupTimeouts == 1);
    s = k->tick(25000);
    assert(s.sendMgmt && k->stats.groupTimeouts == 2);
    s = k->tick(25000);
    assert(s.installGtk);
}

static void testRekeyOnLeave() {
    std::unique_ptr<Core> k = started();
    Sta a(other(1)), b(other(2)), c(other(3));
    const uint32_t ia = join(*k, a, 0), ib = join(*k, b, 0);
    assert(ia != ib && k->count(kUp) == 2);
    uint8_t old[16];
    std::memcpy(old, k->gtk, 16);
    Step s = give(*k, toAp(0xa0, a.me, { 8, 0 }), 10);
    assert(s.dropPeer && !s.sendMgmt && s.who == ia && std::memcmp(s.mac, a.me.data(), 6) == 0 && k->stats.left == 1);
    s = k->tick(10);
    assert(s.sendEapol && std::memcmp(s.mac, b.me.data(), 6) == 0 && std::memcmp(k->gtk, old, 16) == 0);
    const Bytes g1 = sent(*k, s);
    uint8_t plain[32];
    assert(((g1[14 + 97] << 8) | g1[14 + 98]) == 32);
    assert(opd2515_wpa2::aesKeyUnwrap(b.ptk + 16, &g1[14 + 99], 32, plain) && std::memcmp(plain + 8, old, 16) && plain[6] == 2);
    // A newcomer during the change gets the new key with message 3
    associate(*k, c.me, 11);
    s = k->tick(11);
    c.learn(*k, sent(*k, s));
    giveKey(*k, c.answer(0x010a, 1, kStaRsn, true), 11);
    s = k->tick(11);
    const Bytes m3 = sent(*k, s);
    uint8_t kd[48];
    assert(opd2515_wpa2::aesKeyUnwrap(c.ptk + 16, &m3[14 + 99], 56, kd) && kd[22 + 6] == 2 && std::memcmp(kd + 30, plain + 8, 16) == 0);
    giveKey(*k, c.answer(0x030a, 2, {}, false), 11);
    giveKey(*k, b.answer(0x0302, Sta::replay(g1), {}, false), 12);
    s = k->tick(12);
    assert(s.installGtk && std::memcmp(k->gtk, plain + 8, 16) == 0 && k->gtkIdx == 2 && !k->tick(12).any());
    k->gtkReady(true, 12);
    // Somebody who never got a group key leaves: nothing changes. A change waits while message 3 is under way.
    associate(*k, a.me, 1013);
    give(*k, toAp(0xc0, a.me, { 3, 0 }), 1013);
    assert(!k->tick(1013).any());
    associate(*k, a.me, 1014);
    a.learn(*k, sent(*k, k->tick(1014)));
    giveKey(*k, a.answer(0x010a, k->clients[k->find(a.me.data())].replay, kStaRsn, true), 1014);
    const Bytes mine = sent(*k, k->tick(1014));
    give(*k, toAp(0xc0, c.me, { 3, 0 }), 1014);
    assert(!k->tick(1014).any() && !k->rekeying);
    giveKey(*k, a.answer(0x030a, Sta::replay(mine), {}, false), 1015);
    assert(k->tick(1015).sendEapol && k->rekeying && k->tick(1015).sendEapol && !k->tick(1015).any());
    assert(!k->kick(9, 4).any() && !k->kick(3, 4).any());

    // Whoever got message 3 has the group key, also if he goes before message 4, and one who associates again may be somebody else with that address
    for (int how = 0; how < 2; ++how) {
        std::unique_ptr<Core> q = started();
        join(*q, b, 0);
        if (how == 0) {
            associate(*q, a.me, 1);
            a.learn(*q, sent(*q, q->tick(1)));
            assert(!giveKey(*q, a.answer(0x010a, 1, kStaRsn, true), 1).any() && q->tick(1).sendEapol && q->clients[1].state == kWaitM4);
            assert(!q->rekeyWanted && give(*q, toAp(0xc0, a.me, { 3, 0 }), 2).dropPeer);
        } else {
            join(*q, a, 1);
            assert(!q->tick(1).any());
            Bytes re = assocBody();
            re.insert(re.begin() + 4, kAp, kAp + 6);
            s = give(*q, toAp(0x20, a.me, re), 2);
            assert(s.dropPeer && s.addPeer && q->peerReady(s.who, true, 2).sendMgmt && q->tick(2).sendEapol);
        }
        s = q->tick(2);
        assert(s.sendEapol && q->rekeying && std::memcmp(s.mac, b.me.data(), 6) == 0);
        const Bytes m = sent(*q, s);
        assert(opd2515_wpa2::aesKeyUnwrap(b.ptk + 16, &m[14 + 99], 32, plain) && std::memcmp(plain + 8, q->gtk, 16) && plain[6] == 2);
    }
}

// The firmware reports a client as gone. The event comes at any time, also while the worker waits for another answer.
static void testGone() {
    std::unique_ptr<Core> k = started();
    Sta a(other(1)), b(other(2));
    join(*k, a, 0);
    join(*k, b, 0);
    assert(!k->lost(other(7).data()) && !k->tick(1).any());
    assert(k->lost(b.me.data()) && k->count(kUp) == 2);
    Step s = k->tick(1);
    assert(s.sendMgmt && s.dropPeer && std::memcmp(s.mac, b.me.data(), 6) == 0 && k->tx[0] == 0xc0 && k->tx[24] == 4 && s.waitMs == kShortByeMs);
    assert(k->find(b.me.data()) == kNobody && k->rekeyWanted && k->tick(1).sendEapol && k->clients[0].gtkPending);   // the others get a new key
    // It comes back, and the event about its last time arrives late: before the firmware has it, it does not count
    give(*k, toAp(0xb0, b.me, kAuthBody), 1000);
    assert(k->lost(b.me.data()) && !k->clients[1].gone);
    s = give(*k, toAp(0x00, b.me, assocBody()), 1000);
    assert(s.addPeer && k->lost(b.me.data()));
    k->peerReady(s.who, true, 1001);
    assert(!k->clients[s.who].gone && k->clients[s.who].state == kWaitM2);
}

// The station joins an access point, or AirDrop finds a device, with the address of a client. 802.11 has no use for a goodbye here: it would go to
// the one who owns the address now.
static void testYield() {
    for (int state = 0; state < 4; ++state) {
        std::unique_ptr<Core> k = started();
        Sta a(other(1)), b(other(2));
        join(*k, b, 0);
        assert(!k->tick(0).any());
        if (state == 0) give(*k, toAp(0xb0, a.me, kAuthBody), 0);
        if (state == 1 || state == 2) associate(*k, a.me, 0);
        if (state == 2) {
            a.learn(*k, sent(*k, k->tick(0)));
            giveKey(*k, a.answer(0x010a, 1, kStaRsn, true), 0);
        }
        if (state == 3) join(*k, a, 0);
        assert(k->clients[1].state == (state == 0 ? kAuthed : state == 1 ? kWaitM2 : state == 2 ? kWaitM4 : kUp));
        assert(!k->yield(other(9).data()).any() && k->stats.gaveWay == 0 && k->count(kAuthed) == 2);
        const Step s = k->yield(a.me.data());
        assert(!s.sendMgmt && !s.addPeer && s.waitMs == 0 && s.dropPeer == (state != 0));         // only if the firmware has it
        assert(!s.dropPeer || (s.who == 1 && std::memcmp(s.mac, a.me.data(), 6) == 0));
        assert(k->find(a.me.data()) == kNobody && k->find(b.me.data()) == 0 && k->stats.gaveWay == 1 && k->rekeyWanted == (state >= 2));
    }
}

// The clients have confirmed the new group key, and the firmware does not answer, or not well. The key may be in: a second time it would begin its
// packet numbers again (802.11-2020 12.5.3.3.2: never twice the same number with one key). So the next one is new, under the other number.
static void testGroupKeyRefused() {
    for (int refused = 0; refused <= 4; ++refused) {
        std::unique_ptr<Core> k = started();
        Sta a(other(1)), b(other(2)), c(other(3));
        std::vector<Bytes> keys = { Bytes(k->gtk, k->gtk + 16) };
        join(*k, a, 0);
        join(*k, b, 0);
        give(*k, toAp(0xc0, a.me, { 3, 0 }), 1000);
        Step s = k->tick(1000);
        assert(s.sendEapol && !giveKey(*k, b.answer(0x0302, Sta::replay(sent(*k, s)), {}, false), 1001).any());
        uint64_t now = 1001;
        const auto installed = [&] {             // a key that was never in, under the number that was not in use last
            const uint8_t before = k->gtkIdx;
            const Step i = k->tick(now);
            assert(i.installGtk && !i.sendEapol && k->gtkIdx == 3 - before);
            for (const Bytes &x : keys) assert(std::memcmp(x.data(), k->gtk, 16) != 0);
            keys.emplace_back(k->gtk, k->gtk + 16);
        };
        installed();
        for (int i = 0; i < refused; ++i) {
            now += 500;
            k->gtkReady(false, now);
            assert(k->stats.gtkFails == uint32_t(i + 1) && k->broken == (i == 3));
            if (i == 0) {                        // somebody else leaves meanwhile: one change is enough for both
                join(*k, c, now);
                give(*k, toAp(0xc0, c.me, { 3, 0 }), now);
            }
            assert(!k->tick(now + 99).any());
            if (i == 3) break;
            now += 100;
            s = k->tick(now);
            assert(s.sendEapol && k->rekeying);
            const Bytes g1 = sent(*k, s);
            assert(!giveKey(*k, b.answer(0x0302, Sta::replay(g1), {}, false), now).any());
            installed();
            uint8_t plain[32];                   // and the clients were told just that one
            assert(opd2515_wpa2::aesKeyUnwrap(b.ptk + 16, &g1[14 + 99], 32, plain) && std::memcmp(plain + 8, k->gtk, 16) == 0 && plain[6] == k->gtkIdx);
        }
        if (refused == 4) {
            assert(k->broken && !k->tick(now + 100000).any());   // the driver starts it anew
            k->start(config(5745), countingRandom);
            assert(!k->broken && !k->rekeyWanted && k->gtkIdx == 1);
            continue;
        }
        k->gtkReady(true, now);
        assert(!k->tick(now + 100000).any());
        k->gtkReady(false, now);
        assert(!k->broken);                      // four failures in a row, not in all
    }
}

// The hotspot ends: every client is told by its own address, once, and nothing of it is left. 802.11-2020 table 9-49: reason 3 = the sender leaves.
static void testGoodbye() {
    std::unique_ptr<Core> k = started();
    Sta a(other(1)), b(other(2)), c(other(3));
    join(*k, a, 0);
    join(*k, b, 0);
    associate(*k, c.me, 5);                 // still in its handshake
    std::vector<Bytes> told;
    for (Step s = k->goodbye(); s.any(); s = k->goodbye()) {
        assert(s.sendMgmt && s.dropPeer && !s.sendEapol && !s.installPtk && s.txLen == 26u && k->tx[0] == 0xc0 && k->tx[24] == 3 && k->tx[25] == 0);
        assert(std::memcmp(k->tx + 4, s.mac, 6) == 0 && !(k->tx[4] & 1u));
        assert(s.waitMs == (std::memcmp(s.mac, c.me.data(), 6) == 0 ? kShortByeMs : kGoodbyeMs));   // one that is just joining does not sleep
        told.emplace_back(s.mac, s.mac + 6);
        assert(told.size() <= 3u);
    }
    assert(told.size() == 3u && told[0] != told[1] && told[1] != told[2] && told[0] != told[2]);
    assert(k->count(kAuthed) == 0u && !k->tick(6).sendEapol);
    // A beacon every 100 TU, frames to everybody after every second one: the wait covers that
    static_assert(kGoodbyeMs >= 205u && kGoodbyeMs <= 300u && kShortByeMs <= 20u, "one DTIM interval");
}

// Somebody who believes to be in sends data. 802.11-2020 11.3.4.1 (class 3) and table 9-49: reason 7.
static void testStrangers() {
    std::unique_ptr<Core> k = started();
    Sta a(other(1));
    join(*k, a, 0);
    const Bytes own(k->cfg.mac, k->cfg.mac + 6), x = other(7), all(6, 0xff);
    // To the hotspot: data and QoS data, with whatever flags; not management, control, from one access point to another, within a group
    for (uint32_t c = 0; c < 0x10000u; ++c) {
        const bool want = ((c >> 2) & 3u) == 2u && ((c >> 8) & 3u) == 1u;
        assert(isClientData(static_cast<uint16_t>(c), own.data(), x.data(), own.data()) == want);
    }
    assert(!isClientData(0x0188, x.data(), a.me.data(), own.data()) && !isClientData(0x0188, all.data(), x.data(), own.data()));
    assert(!isClientData(0x0188, own.data(), all.data(), own.data()) && !isClientData(0x0188, own.data(), own.data(), own.data()));

    Step s = k->onStranger(x.data());
    assert(s.sendMgmt && !s.dropPeer && !s.addPeer && !s.sendEapol && !s.installPtk && !s.installGtk && s.txLen == 26u);
    const Bytes want = [&] {
        Bytes f = { 0xc0, 0x00, 0x00, 0x00 };
        f.insert(f.end(), x.begin(), x.end());
        f.insert(f.end(), own.begin(), own.end());
        f.insert(f.end(), own.begin(), own.end());
        const uint8_t rest[4] = { 0x00, 0x00, 0x07, 0x00 };
        f.insert(f.end(), rest, rest + 4);
        return f;
    }();
    assert(Bytes(k->tx, k->tx + 26) == want && k->stats.strangersTold == 1u);
    assert(k->count(kUp) == 1u && k->count(kAuthed) == 1u);                      // nothing changed
    assert(!k->onStranger(a.me.data()).any() && !k->onStranger(all.data()).any() && k->stats.strangersTold == 1u);
    associate(*k, other(2), 5);                                                  // in the middle of joining
    assert(!k->onStranger(other(2).data()).any());

    // How often: at once, then after 1, 2, 4 ... 64 s; and from the start again after a longer silence
    Strangers t = {};
    std::vector<uint64_t> told;
    for (uint64_t ms = 5000; ms < 400000; ms += 10) {
        if (t.tell(x.data(), ms)) told.push_back(ms);
    }
    const std::vector<uint64_t> times = { 5000, 6000, 8000, 12000, 20000, 36000, 68000, 132000, 196000, 260000, 324000, 388000 };
    assert(told == times && t.held == 39500u - times.size() && t.crowded == 0u);
    assert(!t.tell(x.data(), 388000 + 63999) && t.tell(x.data(), 388000 + 64000));
    assert(t.tell(x.data(), 2000000) && !t.tell(x.data(), 2000999) && t.tell(x.data(), 2001000));
    // Two at a time do not disturb each other
    Strangers two = {};
    assert(two.tell(x.data(), 0) && two.tell(other(8).data(), 0) && !two.tell(x.data(), 999) && !two.tell(other(8).data(), 999) && two.tell(x.data(), 1000));
    // Invented addresses, a new one each millisecond: eight answers a second at most, and one that is waiting is not pushed out by them
    Strangers many = {};
    assert(many.tell(x.data(), 0));
    uint32_t answers = 0;
    for (uint32_t i = 0; i < 10000; ++i) {
        const uint8_t made[6] = { 0x02, 0x00, 0x00, 0x01, static_cast<uint8_t>(i >> 8), static_cast<uint8_t>(i) };
        answers += many.tell(made, i) ? 1u : 0u;
        if (i < 1000u) assert(!many.tell(x.data(), i));
    }
    assert(answers >= 60u && answers <= 80u && many.crowded == 10000u - answers);
}

static void testManagement() {
    std::unique_ptr<Core> k = started(5745, 2);
    // Probe requests
    const Bytes all(6, 0xff);
    auto probe = [&](const Bytes &da, const Bytes &bssid, const Bytes &body) { return give(*k, mgmt(0x40, da, other(1), bssid, body), 0); };
    Step s = probe(all, all, ssidElem("") + kRates5);
    uint8_t want[512];
    const uint32_t n = buildBss(want, sizeof(want), k->cfg, other(1).data());
    assert(s.sendMgmt && sent(*k, s) == Bytes(want, want + n));
    assert(probe(all, all, ssidElem("Pad AP")).sendMgmt && probe(mac(kAp), mac(kAp), ssidElem("Pad AP") + Bytes{ 3, 1, 149 }).sendMgmt);
    assert(k->stats.probes == 3);
    assert(!probe(all, all, ssidElem("Pad AQ")).any() && !probe(all, all, {}).any() && !probe(all, all, ssidElem("") + Bytes{ 3, 1, 36 }).any());
    assert(!probe(other(7), other(7), ssidElem("Pad AP")).any() && k->stats.probesOther == 4);
    // Authentication
    s = give(*k, toAp(0xb0, other(1), { 3, 0, 1, 0, 0, 0 }), 0);
    assert(k->tx[24] == 3 && k->tx[26] == 2 && k->tx[28] == 13 && k->count(kAuthed) == 0);
    s = give(*k, toAp(0xb0, other(1), { 0, 0, 3, 0, 0, 0 }), 0);
    assert(k->tx[28] == 14 && k->count(kAuthed) == 0 && k->stats.refused == 2 && k->stats.lastStatus == 14);
    // Association without authentication
    s = give(*k, toAp(0x00, other(1), assocBody()), 0);
    assert(s.sendMgmt && k->tx[0] == 0xc0 && k->tx[24] == 9 && k->count(kAuthed) == 0);
    // A refused client keeps its place and may try again
    give(*k, toAp(0xb0, other(1), kAuthBody), 0);
    s = give(*k, toAp(0x00, other(1), assocBody({})), 0);
    assert(s.sendMgmt && !s.addPeer && k->tx[0] == 0x10 && word(k->tx, 24) == (0x0011u | 40u << 16) && k->tx[28] == 0 && k->clients[0].state == kAuthed);
    // Two places: the third pushes out whoever only said hello, never somebody who is in
    associate(*k, other(1), 0);
    give(*k, toAp(0xb0, other(2), kAuthBody), 5);
    give(*k, toAp(0xb0, other(3), kAuthBody), 6);
    assert(k->tx[28] == 0 && k->find(other(2).data()) == kNobody && k->find(other(3).data()) == 1 && k->find(other(1).data()) == 0);
    associate(*k, other(3), 7);
    give(*k, toAp(0xb0, other(4), kAuthBody), 8);
    assert(k->tx[28] == 17 && k->stats.tableFull == 1 && k->count(kAuthed) == 2);
    // Nor somebody who still has time for his key messages. After that the oldest one makes room, and the firmware forgets him.
    assert(!give(*k, toAp(0xb0, other(4), kAuthBody), 699).dropPeer && k->tx[28] == 17 && k->stats.tableFull == 2 && k->stats.pushedOut == 0);
    s = give(*k, toAp(0xb0, other(4), kAuthBody), 700);
    assert(s.sendMgmt && s.dropPeer && !s.addPeer && s.waitMs == 0 && s.who == 0 && std::memcmp(s.mac, other(1).data(), 6) == 0);
    assert(k->tx[0] == 0xb0 && k->tx[28] == 0 && std::memcmp(k->tx + 4, other(4).data(), 6) == 0 && k->stats.pushedOut == 1);
    assert(k->find(other(1).data()) == kNobody && k->find(other(4).data()) == 0 && k->find(other(3).data()) == 1 && !k->clients[0].fwPeer);
    s = give(*k, toAp(0xb0, other(5), kAuthBody), 5000);          // whoever only said hello goes first, however old the others are
    assert(!s.dropPeer && k->find(other(4).data()) == kNobody && k->find(other(3).data()) == 1 && k->stats.pushedOut == 1);
    associate(*k, other(5), 5000);
    s = give(*k, toAp(0xb0, other(6), kAuthBody), 5700);          // both had their time
    assert(s.dropPeer && s.who == 1 && k->find(other(3).data()) == kNobody && k->find(other(5).data()) == 0 && k->stats.pushedOut == 2);
    {   // Whoever knows the passphrase stays
        std::unique_ptr<Core> q = started(5745, 1);
        Sta a(other(1));
        associate(*q, a.me, 0);
        a.learn(*q, sent(*q, q->tick(0)));
        giveKey(*q, a.answer(0x010a, 1, kStaRsn, true), 1);
        assert(!give(*q, toAp(0xb0, other(2), kAuthBody), 60000).dropPeer && q->tx[28] == 17 && q->clients[0].state == kWaitM4);
        giveKey(*q, a.answer(0x030a, Sta::replay(sent(*q, q->tick(1))), {}, false), 2);
        assert(!give(*q, toAp(0xb0, other(2), kAuthBody), 60000).dropPeer && q->tx[28] == 17 && q->clients[0].state == kUp);
    }
    // The firmware could not take the client
    std::unique_ptr<Core> q = started();
    give(*q, toAp(0xb0, other(1), kAuthBody), 0);
    s = give(*q, toAp(0x00, other(1), assocBody()), 0);
    assert(!give(*q, toAp(0x00, other(1), assocBody()), 0).any());
    s = q->peerReady(s.who, false, 0);
    assert(s.sendMgmt && !s.dropPeer && q->tx[26] == 17 && q->count(kAuthed) == 0 && q->stats.peerFails == 1);
    assert(!q->peerReady(0, true, 0).any() && !q->peerReady(200, true, 0).any());
    give(*q, toAp(0xb0, other(1), kAuthBody), 0);
    assert(!q->peerReady(0, true, 0).any() && q->clients[0].state == kAuthed);
    // Another authentication while the keys are being agreed on does not move the timers
    associate(*q, other(1), 0);
    q->tick(0);
    give(*q, toAp(0xb0, other(1), kAuthBody), 50);
    assert(q->tick(100).sendEapol);
    // Comes back while it is still in: the old entry in the firmware goes, the replay counter goes on
    Sta a(other(1));
    join(*q, a, 2000);
    const uint64_t last = q->clients[0].replay;
    s = give(*q, toAp(0xb0, a.me, kAuthBody), 2001);
    assert(s.sendMgmt && !s.dropPeer && q->clients[0].state == kUp);
    Bytes re = assocBody();
    re.insert(re.begin() + 4, kAp, kAp + 6);
    s = give(*q, toAp(0x20, a.me, re), 2001);
    assert(s.dropPeer && s.addPeer && s.who == 0);
    s = q->peerReady(0, true, 2001);
    assert(q->tx[0] == 0x30);
    s = q->tick(2001);
    assert(s.sendEapol && Sta::replay(sent(*q, s)) == last + 1);
    // Frames that are none of our business, each counted once
    const ApStats b = q->stats;
    give(*q, mgmt(0xb0, other(7), other(1), mac(kAp), kAuthBody), 0);
    give(*q, mgmt(0xc0, all, other(1), mac(kAp), { 3, 0 }), 0);
    give(*q, mgmt(0x00, mac(kAp), other(1), other(7), assocBody()), 0);
    assert(q->stats.dropNotOurs == b.dropNotOurs + 3);
    give(*q, toAp(0xb0, mac(kAp), kAuthBody), 0);
    give(*q, toAp(0xb0, { 0x0b, 1, 2, 3, 4, 5 }, kAuthBody), 0);
    assert(q->stats.dropSelf == b.dropSelf + 2);
    give(*q, toAp(0xd0, other(1), { 8, 0, 0, 0 }), 0);
    give(*q, toAp(0xc0, other(9), { 3, 0 }), 0);
    give(*q, toAp(0xc0, other(1), { 3 }), 0);
    give(*q, toAp(0xb0, other(1), { 0, 0, 1, 0, 0 }), 0);
    Bytes protectedFrame = toAp(0xc0, other(1), { 3, 0 });
    protectedFrame[1] = 0x40;
    give(*q, protectedFrame, 0);
    assert(q->stats.dropUnused == b.dropUnused + 1 && q->stats.dropStranger == b.dropStranger + 1 && q->stats.dropMalformed == b.dropMalformed + 3);
    assert(q->count(kAuthed) == 1);
    // With the HT Control field in the header
    Bytes ht = toAp(0xc0, other(1), { 0, 0, 0, 0, 3, 0 });
    ht[1] = 0x80;
    const uint32_t malformed = q->stats.dropMalformed;
    for (size_t len = 0; len < 28; ++len) give(*q, Bytes(ht.begin(), ht.begin() + long(len)), 0);
    assert(q->stats.dropMalformed == malformed + 28);
    assert(give(*q, ht, 0).dropPeer && q->count(kAuthed) == 0);
}

static void testHostile() {
    std::mt19937 rng(12);
    std::unique_ptr<Core> k = started();
    const uint8_t types[] = { 0x00, 0x20, 0x40, 0xa0, 0xb0, 0xc0, 0xd0 };
    Sta a(other(1));
    uint64_t now = 0;
    for (int round = 0; round < 300000; ++round) {
        const uint8_t type = types[rng() % 7];
        Bytes body = type == 0xb0 ? kAuthBody : type == 0x00 ? assocBody() : type == 0x20 ? Bytes(6, 1) + assocBody() : ssidElem("");
        for (uint32_t i = rng() % 4; i; --i) if (!body.empty()) body[rng() % body.size()] = uint8_t(rng());
        if (rng() % 4 == 0) body.resize(rng() % (body.size() + 1));
        Step s = give(*k, toAp(type, other(uint8_t(rng() % 6)), body), now);
        assert(s.txLen <= kTxMax && (!s.addPeer || s.who < kMaxClients));
        if (s.addPeer) k->peerReady(s.who, rng() % 8 != 0, now);
        const uint16_t infos[4] = { 0x010a, 0x030a, 0x0302, uint16_t(rng()) };
        const uint32_t who = rng() % kMaxClients;
        Bytes key = a.answer(infos[rng() % 4], k->clients[who].replay + rng() % 3 - 1, rng() % 2 ? kStaRsn : Bytes(), true);
        std::memcpy(&key[6], k->clients[who].mac, 6);
        for (uint32_t i = rng() % 3; i; --i) key[14 + rng() % (key.size() - 14)] = uint8_t(rng());
        if (rng() % 8 == 0) key.resize(rng() % (key.size() + 1));
        s = giveKey(*k, key, now);
        assert(!s.installPtk);           // nobody without the passphrase gets in
        now += rng() % 200;
        int steps = 0;
        while (k->tick(now).any()) assert(++steps < 64);
    }
    assert(k->stats.joined == 0 && k->count(kUp) == 0);
    assert(k->stats.assocs > 1000 && k->stats.keyTimeouts > 10 && k->stats.eapolReplay > 1000 && k->stats.eapolMic > 1000);
}

static void testWays() {
    uint8_t macs[kMaxClients][6] = {};
    for (uint32_t i = 0; i < kMaxClients; ++i) std::memcpy(macs[i], other(uint8_t(i)).data(), 6);
    const bool up[kMaxClients] = { true, true, false, false };
    auto way = [&](const Bytes &da, uint32_t from, uint32_t len = 60, bool secret = true) {
        const Bytes f = da + other(uint8_t(from)) + Bytes(48, 0);
        return wayFromClient(f.data(), len, secret, macs, up, from);
    };
    assert(way(mac(kAp), 0) == kWayHost && way(other(77), 0) == kWayHost && way(other(1), 0) == kWayAir && way(other(0), 1) == kWayAir);
    assert(way(Bytes(6, 0xff), 0) == kWayBoth && way({ 1, 0, 0x5e, 0, 0, 1 }, 1) == kWayBoth);
    assert(way(other(0), 0) == kWayDrop && way(mac(kAp), 2) == kWayDrop && way(mac(kAp), 4) == kWayDrop && way(mac(kAp), 0, 13) == kWayDrop);
    assert(way(other(2), 0) == kWayHost);
    for (const Bytes &da : { mac(kAp), other(77), other(1), Bytes(6, 0xff) }) assert(way(da, 0, 60, false) == kWayDrop);   // it came in the clear

    const Bytes toOne = other(1) + mac(kAp) + Bytes(48, 0), toAll = Bytes(6, 0xff) + mac(kAp) + Bytes(48, 0);
    const Bytes toGone = other(2) + mac(kAp) + Bytes(48, 0), toGroup = Bytes{ 0x33, 0x33, 0, 0, 0, 1 } + mac(kAp) + Bytes(48, 0);
    assert(wayToClient(toOne.data(), 60, macs, up) && wayToClient(toAll.data(), 60, macs, up) && wayToClient(toGroup.data(), 60, macs, up));
    assert(!wayToClient(toGone.data(), 60, macs, up) && !wayToClient(toOne.data(), 13, macs, up));
    const bool nobody[kMaxClients] = {};
    assert(!wayToClient(toAll.data(), 60, macs, nobody) && !wayToClient(toOne.data(), 60, macs, nobody));
}

static void testNumbers() {   // 802.11-2020 9.2.4.4: fragment number in the low four bits, sequence number above
    uint8_t f[26];
    std::memset(f, 0xee, sizeof(f));
    numberFrame(f, 0x123);
    assert(f[21] == 0xee && f[22] == 0x30 && f[23] == 0x12 && f[24] == 0xee);
    numberFrame(f, 0x1fff);
    assert(f[22] == 0xf0 && f[23] == 0xff);
}

static void testCommandLine() {
    ApCommand c;
    auto good = [&](const char *line, const char *name, const char *pass, uint32_t mhz) {
        std::unique_ptr<char[]> exact(new char[std::strlen(line) + 1]);
        std::memcpy(exact.get(), line, std::strlen(line) + 1);
        const bool ok = parseOn(exact.get(), &c) && c.nameLen == std::strlen(name) && std::memcmp(c.name, name, c.nameLen) == 0 &&
                        c.passLen == std::strlen(pass) && std::memcmp(c.pass, pass, c.passLen) == 0 && c.mhz == mhz;
        return ok;
    };
    auto bad = [&](const char *line) { return !good(line, "", "", 0) && !parseOn(line, &c); };
    assert(good("Pad 12345678", "Pad", "12345678", 0) && good("  Pad   12345678  ", "Pad", "12345678", 0));
    assert(good("Pad 12345678 5180", "Pad", "12345678", 5180) && good("Pad 12345678 2437 ", "Pad", "12345678", 2437));
    assert(good("\"My Pad\" \"eight or more\" 5745", "My Pad", "eight or more", 5745) && good("Pad 12\"45678", "Pad", "12\"45678", 0));
    assert(bad("") && bad("Pad") && bad("Pad 1234567") && bad("Pad 12345678 5190") && bad("Pad 12345678 5260") && bad("Pad 12345678 x"));
    assert(bad("Pad 12345678 5180x") && bad("Pad 12345678 99999999999") && bad("\"\" 12345678") && bad("\"Pad 12345678") && bad("\"Pad\"12345678"));
    assert(bad("123456789012345678901234567890123 12345678") && good("12345678901234567890123456789012 12345678", "12345678901234567890123456789012", "12345678", 0));
    const std::string longest(63, 'p');
    assert(good(("Pad " + longest).c_str(), "Pad", longest.c_str(), 0) && bad(("Pad p" + longest).c_str()));
}

static void testTemplates() {
    uint8_t frame[33], out[256];
    for (uint32_t i = 0; i < sizeof(frame); ++i) frame[i] = uint8_t(i + 1);
    std::memset(out, 0xee, sizeof(out));
    uint32_t n = buildBcnTmplCmd(out, sizeof(out), 2, 17, frame, 33);
    assert(n == 56 + 12 + 4 + 36 + 4 + 28);
    assert(word(out, 0) == (0x67u << 16 | 52) && word(out, 4) == 2 && word(out, 8) == 17 && word(out, 12) == 33);
    for (uint32_t at = 16; at < 56; at += 4) assert(word(out, at) == 0);
    assert(word(out, 56) == (0x69u << 16 | 8) && word(out, 60) == 0 && word(out, 64) == 0);
    assert(word(out, 68) == (0x11u << 16 | 36) && std::memcmp(out + 72, frame, 33) == 0 && out[105] == 0 && out[107] == 0);
    assert(word(out, 108) == 0x12u << 16 && word(out, 112) == (0x12u << 16 | 24) && word(out, 116) == (0x436u << 16 | 20));
    for (uint32_t at = 120; at < 140; at += 4) assert(word(out, at) == 0);
    assert(out[140] == 0xee);
    for (uint32_t cap = 0; cap < n; ++cap) {
        std::unique_ptr<uint8_t[]> small(new uint8_t[cap]);
        assert(buildBcnTmplCmd(small.get(), cap, 2, 17, frame, 33) == 0);
    }
    std::memset(out, 0xee, sizeof(out));
    n = buildPrbTmplCmd(out, sizeof(out), 2, frame, 32);
    assert(n == 16 + 12 + 4 + 32 + 28);
    assert(word(out, 0) == (0x68u << 16 | 12) && word(out, 4) == 2 && word(out, 8) == 32 && word(out, 12) == 0);
    assert(word(out, 16) == (0x69u << 16 | 8) && word(out, 28) == (0x11u << 16 | 32) && std::memcmp(out + 32, frame, 32) == 0);
    assert(word(out, 64) == (0x12u << 16 | 24) && word(out, 68) == (0x460u << 16 | 20) && word(out, 88) == 0 && out[92] == 0xee);
    for (uint32_t cap = 0; cap < n; ++cap) {
        std::unique_ptr<uint8_t[]> small(new uint8_t[cap]);
        assert(buildPrbTmplCmd(small.get(), cap, 2, frame, 32) == 0);
        assert(buildPrbTmplCmd(small.get(), cap, 2, frame, 29) == 0);
    }
    uint8_t wmm[124];
    assert(buildWmmCmd(wmm, 2) == 124 && word(wmm, 4) == 2);
    const uint32_t want[4][4] = { { 15, 63, 3, 0 }, { 15, 1023, 7, 0 }, { 7, 15, 1, 94 }, { 3, 7, 1, 47 } };   // BE, BK, VI, VO
    for (uint32_t ac = 0; ac < 4; ++ac)
        for (uint32_t i = 0; i < 4; ++i) assert(word(wmm, 12 + ac * 28 + i * 4) == want[ac][i]);
}

static void testClientAssocCommand() {
    ClientCaps k;
    uint8_t out[1024];
    // A phone with 802.11ac, two streams
    assert(assocStatus(assocBody(), false, &k) == 0);
    uint32_t n = buildClientAssocCmd(out, sizeof(out), 2, kSta, 3, k, config(5745));
    assert(n == 0x118 + 4 + 8 + 4 + 16 + 24 + 4 + 72 + 12);
    assert(word(out, 0) == (0x65u << 16 | 0x114) && std::memcmp(out + 4, kSta, 6) == 0 && word(out, 0x0c) == 2 && word(out, 0x10) == 1);
    assert(word(out, 0x14) == 3 && word(out, 0x1c) == 0x0431 && word(out, 0x20) == 10 && word(out, 0x24) == 0x01ef);
    // QOS, NEED_PTK, HT, 40 MHz, LDPC, SPATIAL_MUX, VHT, 80 MHz, STBC. Never AUTH: the keys come first.
    assert(word(out, 0x18) == (0x2u | 0x4 | 0x1000 | 0x2000 | 0x8000 | 0x10000 | 0x200000 | 0x2000000 | 0x4000000));
    assert(word(out, 0x28) == 1048575 && word(out, 0x2c) == 4 && word(out, 0x30) == 0x0f && word(out, 0x34) == 2 && word(out, 0x38) == 0x03800030u);
    assert(word(out, 0x3c) == 10 && word(out, 0x48) == 8 && word(out, 0x4c) == 16 && word(out, 0xac) == 0x0b && word(out, 0xb4) == 0xffffffffu);
    assert(word(out, 0xfc) == 2 && word(out, 0x104) == 0);
    assert(word(out, 0x118) == (0x11u << 16 | 8) && std::memcmp(out + 0x11c, kRates5.data() + 2, 8) == 0);
    assert(word(out, 0x124) == (0x11u << 16 | 16) && out[0x128] == 0 && out[0x137] == 15);
    assert(word(out, 0x138) == (0x66u << 16 | 20) && word(out, 0x13c) == 780 && word(out, 0x140) == 0xfffa && word(out, 0x144) == 780 && word(out, 0x148) == 0xfffa);
    assert(word(out, 0x150) == 0x12u << 16 && word(out, 0x154) == (0x12u << 16 | 0x44) && word(out, 0x158) == (0x3d0u << 16 | 0x40));
    assert(word(out, n - 12) == 0x12u << 16 && word(out, n - 8) == 0x12u << 16 && word(out, n - 4) == 0x12u << 16);
    for (uint32_t cap = 0; cap < n; ++cap) {
        std::unique_ptr<uint8_t[]> small(new uint8_t[cap]);
        assert(buildClientAssocCmd(small.get(), cap, 2, kSta, 3, k, config(5745)) == 0);
    }
    // One stream in 802.11ac; the client can receive more than it sends
    assert(assocStatus(assocBody(kStaRsn, htCap(0x0062, 0x03, 0xff, 0) + vhtCap(0x00000020u, 0xfffe, 0xfffd) + kWmmInfo), false, &k) == 0);
    buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(5745));
    assert(word(out, 0x34) == 1 && word(out, 0x4c) == 8 && word(out, 0x28) == 8191 && word(out, 0x2c) == 0 && word(out, 0x30) == 0x0e);
    assert(word(out, 0x18) == (0x2u | 0x4 | 0x1000 | 0x2000 | 0x40000 | 0x2000000 | 0x4000000));
    assert(word(out, 0x134) == 390 && word(out, 0x138) == 0xfffd && word(out, 0x13c) == 390 && word(out, 0x140) == 0xfffe);
    // Two streams in, one out; and a client with four of each
    assert(assocStatus(assocBody(kStaRsn, htCap(0x01ef, 0x17, 0xff, 0xff) + vhtCap(0, 0xfffa, 0xfffe) + kWmmInfo), false, &k) == 0);
    buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(5745));
    assert(word(out, 0x34) == 2 && word(out, 0x140) == 0xfffe && word(out, 0x148) == 0xfffa);
    assert(assocStatus(assocBody(kStaRsn, htCap(0x01ef, 0x17, 0xff, 0xff) + vhtCap(0, 0xffaa, 0xffa5) + kWmmInfo), false, &k) == 0);
    buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(5745));
    assert(word(out, 0x34) == 2 && word(out, 0x140) == 0xfff5 && word(out, 0x148) == 0xfffa);
    // Short guard interval at 40 MHz only, used at 20 MHz
    assert(assocStatus(assocBody(kStaRsn, htCap(0x004e, 0x1f, 0xff, 0xff) + kWmmInfo), false, &k, 5825) == 0);
    buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(5825));
    assert(word(out, 0x30) == 0x09);
    // 802.11n: 40 MHz only when both can; 20 MHz with its own short guard interval bit
    assert(assocStatus(assocBody(kStaRsn, htCap(0x006e, 0x1f, 0xff, 0xff) + kWmmInfo), false, &k) == 0 && !k.vht);
    buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(5745));
    assert(word(out, 0x3c) == 6 && word(out, 0x30) == 0x0f && word(out, 0x28) == 65535 && word(out, 0x2c) == 16 && word(out, 0x38) == 0);
    assert(word(out, 0x18) == (0x2u | 0x4 | 0x1000 | 0x2000 | 0x200000) && word(out, 0x13c) == 0 && word(out, 0x140) == 0);
    buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(5825));
    assert(word(out, 0x3c) == 4 && word(out, 0x30) == 0x0d && word(out, 0x18) == (0x2u | 0x4 | 0x1000 | 0x200000));
    const Bytes rates24 = { 1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 50, 4, 0x30, 0x48, 0x60, 0x6c };
    const Bytes body24 = Bytes{ 0x31, 4, 10, 0 } + ssidElem("Pad AP") + rates24 + kStaRsn + htCap(0x002c, 0x17, 0xff, 0xff) + kWmmInfo;
    assert(assocStatus(body24, false, &k, 2437) == 0 && k.numRates == 12);
    n = buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(2437));
    assert(word(out, 0x3c) == 5 && word(out, 0x104) == 0x0c && word(out, 0x48) == 12 && n == 0x118 + 4 + 12 + 4 + 16 + 24 + 4 + 72 + 12);
    // Neither: 802.11a and 802.11g, one stream, no 802.11n fields at all
    assert(assocStatus(assocBody(kStaRsn, {}), false, &k) == 0);
    n = buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(5745));
    assert(word(out, 0x18) == 0x4 && word(out, 0x3c) == 0 && word(out, 0x24) == 0 && word(out, 0x28) == 0 && word(out, 0x30) == 0);
    assert(word(out, 0x34) == 1 && word(out, 0x4c) == 0 && word(out, 0x124) == 0x11u << 16 && n == 0x118 + 4 + 8 + 4 + 24 + 4 + 72 + 12);
    k.numRates = 0;
    assert(buildClientAssocCmd(out, sizeof(out), 2, kSta, 1, k, config(2437)) && word(out, 0x3c) == 1);
}

// A client asks for the association again because our answer got lost. Linux asks three times, 200 ms apart (IEEE80211_ASSOC_TIMEOUT and
// IEEE80211_ASSOC_MAX_TRIES of net/mac80211/mlme.c), and then begins anew; message 1 is lost on it until it has the answer.
static void testAskedAgain() {
    for (int lost = 1; lost <= 3; ++lost) {      // so many answers do not arrive
        std::unique_ptr<Core> k = started();
        Sta a(other(1));
        associate(*k, a.me, 1000);
        Step s = k->tick(1000);
        assert(s.sendEapol && Sta::replay(sent(*k, s)) == 1);
        uint64_t now = 1000;
        for (int i = 1; i <= lost; ++i) {
            for (const uint64_t next = now + 200; now < next; ++now) while (k->tick(now).any()) {}
            if (i == 3) give(*k, toAp(0xb0, a.me, kAuthBody), now);
            s = give(*k, toAp(0x00, a.me, assocBody()), now);
            // Status 0, the same number, and nothing for the firmware to do
            assert(s.sendMgmt && !s.addPeer && !s.dropPeer && !s.sendEapol && k->tx[0] == 0x10 && word(k->tx, 24) == 0x0011u && k->tx[28] == 1 && k->tx[29] == 0xc0);
            assert(std::memcmp(k->tx + 4, a.me.data(), 6) == 0);
        }
        s = k->tick(now);                        // message 1 follows at once
        assert(s.sendEapol);
        a.learn(*k, sent(*k, s));
        assert(!giveKey(*k, a.answer(0x010a, Sta::replay(sent(*k, s)), kStaRsn, true), now).any());
        s = k->tick(now);
        assert(s.sendEapol && giveKey(*k, a.answer(0x030a, Sta::replay(sent(*k, s)), {}, false), now).installPtk);
        assert(k->stats.assocs == 1 && k->stats.assocRepeats == uint32_t(lost) && k->stats.joined == 1);
    }
    // After the answer it has the time of a new client: 100 ms and three seconds, and the answer to an earlier message 1 is good
    std::unique_ptr<Core> k = started();
    Sta a(other(1));
    associate(*k, a.me, 0);
    Step s = k->tick(0);
    const Bytes first = sent(*k, s);
    while (k->tick(1100).any()) {}
    Bytes re = assocBody();
    re.insert(re.begin() + 4, kAp, kAp + 6);
    associate(*k, other(2), 1100);
    while (k->tick(1100).any()) {}
    s = give(*k, toAp(0x20, other(2), re), 1200);
    assert(s.sendMgmt && k->tx[0] == 0x30 && k->tx[28] == 2);
    int n = 0;
    for (uint64_t t = 1200; t < 4200; ++t) while ((s = k->tick(t)).any()) if (s.who == 1) { assert(s.sendEapol); ++n; }
    assert(n == 3);
    assert(k->tick(4200).dropPeer && k->find(other(2).data()) == kNobody);
    associate(*k, a.me, 10000);
    s = k->tick(10000);
    a.learn(*k, sent(*k, s));
    const uint64_t replay = Sta::replay(sent(*k, s));
    assert(replay == 1);
    assert(give(*k, toAp(0x00, a.me, assocBody()), 10200).sendMgmt && k->tick(10200).sendEapol);
    assert(!giveKey(*k, a.answer(0x010a, replay, kStaRsn, true), 10201).any() && k->clients[0].state == kWaitM4);
    // Other abilities: not within the second after the first request, then as somebody new
    std::unique_ptr<Core> q = started();
    associate(*q, a.me, 0);
    assert(!give(*q, toAp(0x00, a.me, assocBody(kStaRsn, kWmmInfo)), 999).any() && q->stats.dropRepeats == 1);
    s = give(*q, toAp(0x00, a.me, assocBody(kStaRsn, kWmmInfo)), 1000);
    assert(s.addPeer && s.dropPeer && !q->clients[0].caps.ht);
    // Four answers, then silence, and whoever only asks is out again
    std::unique_ptr<Core> r = started();
    associate(*r, a.me, 0);
    for (int i = 0; i < 4; ++i) assert(give(*r, toAp(0x00, a.me, assocBody()), 10).sendMgmt);
    assert(!give(*r, toAp(0x00, a.me, assocBody()), 10).any() && r->stats.dropRepeats == 1 && r->stats.assocRepeats == 4);
}

// The worker's loop with somebody who does not know the passphrase. The firmware takes `costMs` to create a client and to delete one, in which more
// frames arrive. What counts: how long one turn takes, how many clients the firmware creates, and whether somebody who knows it gets in.
enum Flooder { kSameAddress, kManyAndGoodbye, kManyAndSilence };
struct Flood { uint64_t longest; unsigned created, deleted; bool in; };
static Flood flood(uint32_t everyMs, uint32_t costMs, Flooder who, bool withClient) {
    std::unique_ptr<Core> k = started();
    std::vector<Bytes> queue;
    uint64_t now = 0, next = 0, nextReal = 5000;
    uint32_t number = 0, tries = 0;
    Flood f = {};
    Sta real(other(1));
    const auto put = [&](const Bytes &b) { if (queue.size() < 16) queue.push_back(b); };
    const auto arrive = [&] {
        for (; next <= now; next += everyMs) {
            const Bytes from = who == kSameAddress ? other(0x66) : Bytes{ 0x0a, 1, 2, 3, uint8_t(number >> 8), uint8_t(number) };
            if (who != kSameAddress || number == 0) put(toAp(0xb0, from, kAuthBody));
            put(toAp(0x00, from, assocBody()));
            if (who == kManyAndGoodbye) put(toAp(0xc0, from, { 3, 0 }));
            number++;
        }
        if (withClient && !f.in && now >= nextReal) {
            put(toAp(0xb0, real.me, kAuthBody));
            put(toAp(0x00, real.me, assocBody()));
            nextReal += 100 + ++tries * 37 % 100;   // a phone tries again after a while, not in step with anybody
        }
    };
    const auto pass = [&](uint64_t ms) { now += ms; arrive(); };
    const auto work = [&](Step s, Turn &t) {     // as the driver does it
        while (s.any()) {
            t.did(s);
            if (s.dropPeer) { f.deleted++; pass(s.waitMs + costMs); }
            if (!s.addPeer) return;
            f.created++;
            pass(costMs);
            s = k->peerReady(s.who, true, now);
        }
    };
    while (now < 60000) {
        arrive();
        const uint64_t began = now;
        Turn t = { uint32_t(queue.size()), false };
        while (t.frame()) {
            work(give(*k, queue.front(), now), t);
            queue.erase(queue.begin());
        }
        for (Step s; !t.waited && (s = k->tick(now)).any();) {
            if (s.sendEapol && std::memcmp(s.mac, real.me.data(), 6) == 0 && !f.in) {   // the real client answers
                const Bytes m = sent(*k, s);
                if (k->clients[s.who].state == kWaitM2) { real.learn(*k, m); giveKey(*k, real.answer(0x010a, Sta::replay(m), kStaRsn, true), now); }
                else f.in = giveKey(*k, real.answer(0x030a, Sta::replay(m), {}, false), now).installPtk;
            }
            work(s, t);
        }
        if (now - began > f.longest) f.longest = now - began;
        now++;                                   // the station's frames, the scan, everything else of the worker
    }
    return f;
}

static void testFlood() {
    // One thing that the firmware has to answer ends the turn; an answer of ours does not
    for (int what = 0; what < 6; ++what) {
        Step s = {};
        (what == 0 ? s.addPeer : what == 1 ? s.dropPeer : what == 2 ? s.installPtk : what == 3 ? s.installGtk : what == 4 ? s.sendMgmt : s.sendEapol) = true;
        Turn t = { 2, false };
        assert(t.frame());
        t.did(s);
        t.did(Step{});
        assert(t.waited == (what < 4) && t.frame() == (what >= 4) && !t.frame());
    }
    for (uint32_t every : { 1u, 5u, 15u, 50u, 170u, 300u }) {
        for (uint32_t cost : { 10u, 20u, 800u }) {
            const uint64_t most = 2u * cost + kShortByeMs;   // one client goes and one comes
            const Flood one = flood(every, cost, kSameAddress, true);
            assert(one.longest <= most && one.in);
            assert(one.created <= 62);           // once a second
            for (Flooder who : { kManyAndGoodbye, kManyAndSilence }) {
                const Flood many = flood(every, cost, who, true);
                assert(many.longest <= most && many.created <= 4 + 60000 / 250);
                if (every >= 170 && cost < 800) assert(many.in);   // the places are full of others all the time; a faster flood leaves him no turn
            }
        }
    }
    // Four at once are no flood; the fifth waits
    std::unique_ptr<Core> k = started();
    for (uint8_t i = 0; i < 4; ++i) associate(*k, other(i), 100);
    give(*k, toAp(0xc0, other(0), { 3, 0 }), 100);
    give(*k, toAp(0xb0, other(9), kAuthBody), 100);
    assert(!give(*k, toAp(0x00, other(9), assocBody()), 100).any() && !give(*k, toAp(0x00, other(9), assocBody()), 349).any() && k->stats.dropCreates == 2);
    assert(give(*k, toAp(0x00, other(9), assocBody()), 350).addPeer);
}

// wmi_vdev_install_key_complete_event_fixed_param of wmi_unified.h: header, vdev_id, peer_macaddr (8 bytes), key_ix, key_flags, status
static void testKeyAnswers() {
    const auto event = [](uint8_t vdev, uint8_t status) {
        return Bytes{ 0x18, 0, 0, 0, vdev, 0, 0, 0 } + other(1) + Bytes{ 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, status, 0, 0, 0 };
    };
    KeyAnswer w = {};
    const auto take = [&](const Bytes &e, size_t len) {
        std::unique_ptr<uint8_t[]> copy(new uint8_t[len]);
        std::memcpy(copy.get(), e.data(), len);
        return w.take(copy.get(), uint32_t(len));
    };
    w.ask();
    assert(!w.got && !w.ok());
    // The station's and AirDrop's, good or bad: left to them, and the hotspot goes on waiting
    for (uint8_t vdev : { 0, 1 }) {
        for (uint8_t status : { 0, 1 }) assert(!take(event(vdev, status), 28) && !w.got && w.status == 0xff);
    }
    // Too short: without an interface it is not ours, without a status it is no answer
    for (size_t len = 0; len < 8; ++len) assert(!take(event(2, 0), len) && !w.got);
    for (size_t len = 8; len < 28; ++len) assert(take(event(2, 0), len) && !w.got && w.status == 0xff);
    for (size_t len = 0; len < 28; ++len) assert(!take(event(0, 0), len) && !w.got);
    assert(w.cut == 20 && !w.ok());
    assert(take(event(2, 0), 28) && w.ok());
    assert(!take(event(0, 1), 28) && w.ok());      // a bad one of the station does not spoil it either
    w.ask();
    assert(!w.ok() && take(event(2, 3), 28) && w.got && !w.ok() && w.status == 3);
}

// WMI_PEER_CREATE_CONF, _ASSOC_CONF and _DELETE_RESP of wmi_unified.h: header, vdev_id, peer_macaddr (8 bytes), and in the first two status
static void testPeerAnswers() {
    const auto event = [](const Bytes &m, uint32_t status) {
        Bytes e = Bytes{ 0x10, 0, 0, 0, 2, 0, 0, 0 } + m + Bytes{ 0, 0, uint8_t(status), 0, 0, 0 };
        return e;
    };
    PeerAnswer w = {};
    const auto take = [&](const Bytes &e, size_t len, bool hasStatus) {
        std::unique_ptr<uint8_t[]> copy(new uint8_t[len]);
        std::memcpy(copy.get(), e.data(), len);
        w.take(copy.get(), uint32_t(len), hasStatus);
    };
    w.ask(other(1).data());
    assert(!w.got && !w.ok());
    take(event(other(1), 0), 20, true);
    assert(w.ok());
    // The firmware was asked about 1 and said nothing in time; now it is asked about 2, and the answer about 1 comes first
    w.ask(other(1).data());
    w.ask(other(2).data());
    assert(!w.got && !w.ok() && w.status == 0xff);
    take(event(other(1), 0), 20, true);
    assert(!w.got && !w.ok() && w.others == 1);
    take(event(other(2), 1), 20, true);
    assert(w.got && !w.ok() && w.status == 1);
    w.ask(other(2).data());
    take(event(other(2), 0), 20, false);
    assert(w.ok());
    w.ask(other(2).data());
    for (size_t len = 0; len < 20; ++len) take(event(other(2), 0), len, true);
    for (size_t len = 0; len < 14; ++len) take(event(other(2), 0), len, false);
    assert(!w.got && w.others == 35);
    take(event(other(2), 0), 14, false);
    assert(w.ok());
    w.ask(other(2).data());
    take(event(Bytes(6, 0), 1), 20, true);
    assert(w.got && w.status == 1 && w.others == 35);
}

static opd2515_dp::HttPeerMapInfo mapOf(uint8_t vdev, uint16_t id, const Bytes &m, uint16_t ast = 7) {
    opd2515_dp::HttPeerMapInfo i = {};
    i.valid = i.hasAst = true;
    i.vdevId = vdev; i.peerId = id; i.ast = ast; i.cacheSet = 3; i.queues = 5;
    std::memcpy(i.mac, m.data(), 6);
    return i;
}

// Frames stay in the rings while their sender leaves, while the firmware takes its number back and while the hotspot ends. The tablet's own
// connection (interface 0, number 1) must see its access point's frames and none of those.
static void testRxOwner() {
    const Bytes router = { 0xaa, 1, 2, 3, 4, 5 }, phone1 = mac(kSta), phone2 = other(0x31), laptop = other(0x32);
    opd2515_dp::HttPeers peers = {};
    auto k = started();
    const auto owner = [&](uint16_t id, const Bytes &from, bool on = true) { return rxOwner(peers, id, from.data(), on ? k.get() : nullptr); };
    peers.map(mapOf(0, 1, router));
    peers.map(mapOf(2, 2, mac(kAp)));
    associate(*k, phone1, 1000);
    assert(owner(3, phone1) == kRxClient);                       // its map is still on the way, or never comes
    peers.map(mapOf(2, 3, phone1));
    associate(*k, phone2, 1000);
    peers.map(mapOf(2, 4, phone2));
    assert(owner(3, phone1) == kRxClient && owner(4, phone2) == kRxClient && owner(1, router) == kRxNotOurs);
    assert(owner(3, phone2) == kRxStranger && owner(3, laptop) == kRxStranger);
    assert(owner(1, laptop) == kRxNotOurs && owner(1, phone1) == kRxNotOurs);   // over the router, even if it is a client here as well
    assert(owner(9, laptop) == kRxNotOurs && owner(9, laptop, false) == kRxNotOurs);

    // It says goodbye and goes on sending: first the address is forgotten, then the number is taken back
    const Step s = give(*k, toAp(0xc0, phone1, { 3, 0 }), 2000);
    assert(s.dropPeer && k->find(phone1.data()) == kNobody);
    assert(owner(3, phone1) == kRxLate);
    peers.unmap(3);
    assert(owner(3, phone1) == kRxLate && owner(3, phone1, false) == kRxLate && owner(3, laptop) == kRxLate);
    assert(owner(4, phone2) == kRxClient && owner(1, router) == kRxNotOurs);
    // It is back under another number: what it sent under the old one is of no use, its key is gone
    associate(*k, phone1, 3000);
    peers.map(mapOf(2, 5, phone1));
    assert(owner(5, phone1) == kRxClient && owner(3, phone1) == kRxLate);
    // The hotspot ends: what is left of its clients still belongs to nobody
    k->stop();
    assert(owner(4, phone2, false) == kRxLate && owner(5, phone1, false) == kRxLate && owner(2, mac(kAp), false) == kRxLate);
    peers.unmap(5); peers.unmap(4); peers.unmap(2);
    assert(owner(4, phone2, false) == kRxLate && owner(5, phone1, false) == kRxLate && owner(1, router, false) == kRxNotOurs);
    // The station joins another access point, which gets a number that a client had
    peers.unmap(1);
    assert(owner(1, router, false) == kRxNotOurs);
    const Bytes router2 = { 0xaa, 1, 2, 3, 4, 6 };
    peers.map(mapOf(0, 4, router2));
    assert(owner(4, router2, false) == kRxNotOurs && owner(5, phone1, false) == kRxLate && peers.goneFrom(4) == peers.kNoVdev);
}

static void testPeerNumbers() {
    opd2515_dp::HttPeers p = {};
    p.map(mapOf(2, 3, other(1), 40));
    p.map(mapOf(1, 4, other(1), 41));    // the same address on another interface is another peer
    const opd2515_dp::HttPeer *a = p.find(3);
    assert(a && a->vdevId == 2 && a->ast == 40 && a->hasAst && a->cacheSet == 3 && a->queues == 5 && std::memcmp(a->mac, other(1).data(), 6) == 0);
    assert(p.find(4) && p.find(4)->vdevId == 1 && !p.find(5) && p.goneFrom(3) == p.kNoVdev);
    p.map(mapOf(2, 3, other(2), 42));    // the number has a new owner
    assert(p.find(3)->ast == 42 && std::memcmp(p.find(3)->mac, other(2).data(), 6) == 0);
    p.map(mapOf(2, 6, other(2), 43));    // the owner has a new number; the unmap of the old one comes later or never
    assert(!p.find(3) && p.goneFrom(3) == 2 && p.find(6)->ast == 43);
    p.map(mapOf(1, 6, other(1), 44));    // both at once: address 1 on interface 1 had number 4
    assert(p.find(6)->vdevId == 1 && !p.find(4) && p.goneFrom(4) == 1 && p.goneFrom(6) == p.kNoVdev);
    unsigned used = 0;
    for (const opd2515_dp::HttPeer &e : p) used += e.inUse;
    assert(used == 1);
    p.map(mapOf(0, 22, other(9)));       // 22 and 38 are the same in the low four bits
    p.map(mapOf(0, 38, other(10)));
    assert(p.find(6) && p.find(22) && p.find(38));
    p.unmap(22);
    p.unmap(38);
    p.unmap(9);
    assert(p.goneFrom(9) == p.kNoVdev);  // never seen
    // The last 32 numbers are remembered, each once
    for (uint16_t i = 100; i < 140; ++i) { p.map(mapOf(2, i, other(uint8_t(i)))); p.unmap(i); }
    for (uint16_t i = 100; i < 140; ++i) assert(p.goneFrom(i) == (i < 108 ? p.kNoVdev : 2));
    for (int i = 0; i < 50; ++i) { p.map(mapOf(0, 139, other(5))); p.unmap(139); }
    assert(p.goneFrom(139) == 0 && p.goneFrom(138) == 2);
    // More peers than places: none is written beyond the table, the newest is there
    for (uint16_t i = 200; i < 220; ++i) p.map(mapOf(0, i, other(uint8_t(i))));
    used = 0;
    for (const opd2515_dp::HttPeer &e : p) used += e.inUse;
    assert(used == 16 && p.find(219));
}

int main() {
    testVectors();
    testChannels();
    testWish();
    testAirDrop();
    testConfig();
    testBeacon();
    testRsnRules();
    testAssocRequest();
    testGoldenHandshake();
    testLoopback();
    testKeyChecks();
    testTimers();
    testRekeyOnLeave();
    testGone();
    testYield();
    testGroupKeyRefused();
    testGoodbye();
    testStrangers();
    testAskedAgain();
    testFlood();
    testPeerAnswers();
    testKeyAnswers();
    testRxOwner();
    testPeerNumbers();
    testManagement();
    testHostile();
    testWays();
    testNumbers();
    testCommandLine();
    testTemplates();
    testClientAssocCommand();
    std::puts("wifi_ap_host_test: PASS");
    return 0;
}
