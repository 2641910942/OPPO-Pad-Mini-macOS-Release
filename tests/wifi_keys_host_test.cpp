// SPDX-License-Identifier: BSD-2-Clause-Patent
// The keys of a Wi-Fi connection (Opd2515Wpa2.h) with a small model of the access point and of the firmware: no key is installed twice, no message is
// taken twice, and nobody without the password can take the keys in use away.
// Expected values: IEEE 802.11-2020 12.7, wpa_supplicant's rules for keys (src/rsn_supp/wpa.c).
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "Opd2515Wpa2.h"

using opd2515_wpa2::EapolAction;
using opd2515_wpa2::Wpa2Session;
using Bytes = std::vector<uint8_t>;

static const uint8_t kSta[6] = {0x02,0x25,0x15,0x77,0x50,0x01}, kAp[6] = {0x06,0xbb,0xcc,0xdd,0xee,0xff};

static Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes b;
    for (const Bytes &p : parts) b.insert(b.end(), p.begin(), p.end());
    return b;
}

// The access point's side as hostapd has it: numbers of the key messages go up, a station's frame must have a higher packet number than the last one
struct KeyAp {
    uint8_t pmk[32], anonce[32], snonce[32], ptk[48];
    uint8_t gtk[16], gtkIdx = 1, nextGtk[16], nextIdx = 0;
    uint64_t counter = 0, lastPn = 0;
    bool ptkIn = false;
    uint32_t tooOld = 0, received = 0;

    explicit KeyAp(uint8_t fill = 0xa0) {
        memset(pmk, 0x3c, 32);
        memset(gtk, 0x21, 16);
        memset(anonce, fill, 32);
    }
    Bytes message(uint16_t info, const Bytes &data, bool signedOne) {
        const size_t n = data.empty() ? 0 : data.size() + 8;
        Bytes f(113 + n, 0);
        memcpy(&f[0], kSta, 6); memcpy(&f[6], kAp, 6);
        f[12] = 0x88; f[13] = 0x8e; f[14] = 2; f[15] = 3; f[16] = uint8_t((95 + n) >> 8); f[17] = uint8_t(95 + n);
        f[18] = 2; f[19] = uint8_t(info >> 8); f[20] = uint8_t(info); f[22] = 16;
        ++counter;
        for (int i = 0; i < 8; ++i) f[23 + i] = uint8_t(counter >> (56 - 8 * i));
        if (info & 8) memcpy(&f[31], anonce, 32);
        f[111] = uint8_t(n >> 8); f[112] = uint8_t(n);
        if (n) assert(opd2515_wpa2::aesKeyWrap(ptk + 16, data.data(), data.size(), &f[113]));
        if (signedOne) sign(f);
        return f;
    }
    void sign(Bytes &f) const {
        uint8_t mic[20];
        memset(&f[95], 0, 16);
        opd2515_wpa2::hmacSha1(ptk, 16, &f[14], f.size() - 14, nullptr, 0, mic);
        memcpy(&f[95], mic, 16);
    }
    static Bytes kde(uint8_t idx, const uint8_t *key, uint8_t n = 16) {
        return cat({ { 0xdd, uint8_t(6 + n), 0, 0x0f, 0xac, 1, idx, 0 }, Bytes(key, key + n) });
    }
    static Bytes igtkKde(uint8_t idx, uint8_t fill) {   // the key that signs the management broadcasts (802.11w)
        return cat({ { 0xdd, 28, 0, 0x0f, 0xac, 9, idx, 0, 1, 0, 0, 0, 0, 0 }, Bytes(16, fill) });
    }
    Bytes m1() { return message(0x008a, {}, false); }
    void takesM2(const uint8_t *f) {
        memcpy(snonce, f + 31, 32);
        opd2515_wpa2::deriveWpa2Ptk(pmk, kAp, kSta, anonce, snonce, ptk);
        Bytes again(f, f + 18 + (f[16] << 8 | f[17]));
        sign(again);
        assert(memcmp(&again[95], f + 95, 16) == 0);              // else the access point throws the station out
    }
    Bytes m3() { return message(0x13ca, kde(gtkIdx, gtk), true); }
    Bytes g1(uint8_t fill) {
        memset(nextGtk, fill, 16);
        nextIdx = uint8_t(3 - gtkIdx);
        return message(0x1382, kde(nextIdx, nextGtk), true);
    }
    Bytes g1Again() { return message(0x1382, kde(nextIdx, nextGtk), true); }
    void takesG2() { memcpy(gtk, nextGtk, 16); gtkIdx = nextIdx; }
    void takesM4() { ptkIn = true; lastPn = 0; }
    void takesData(uint64_t pn, const uint8_t *tk) {
        if (!ptkIn || memcmp(tk, ptk + 32, 16) != 0) return;
        if (pn <= lastPn) { tooOld++; return; }
        lastPn = pn;
        received++;
    }
};

// The firmware's keys, and the part of wifiHandleEapolRx() that uses them
struct KeySta {
    Wpa2Session s;
    uint8_t tk[16], gtk[4][16] = {};
    uint64_t pn = 0;
    uint32_t ptkInstalls = 0, gtkInstalls = 0, igtkInstalls = 0, gtkFailures = 0;   // gtkFailures: the next ones go wrong
    uint8_t reply[256], scratch[512];
    EapolAction last = {};

    KeySta() {
        uint8_t pmk[32], snonce[32];
        memset(pmk, 0x3c, 32); memset(snonce, 0x5a, 32); memset(tk, 0, 16);
        opd2515_wpa2::wpa2InitSession(&s, kSta, kAp, pmk, snonce);
    }
    bool groupKey() {
        if (last.installGtk) {
            if (gtkFailures) { gtkFailures--; return false; }
            gtkInstalls++;
            memcpy(gtk[s.gtkKeyIdx], s.gtk, 16);
            opd2515_wpa2::wpa2GtkIn(&s);
        }
        if (last.installIgtk) {
            igtkInstalls++;
            opd2515_wpa2::wpa2IgtkIn(&s);
        }
        return true;
    }
    bool takes(const Bytes &f) {   // true: it answered
        last = opd2515_wpa2::wpa2ProcessEapol(&s, f.data(), uint32_t(f.size()), reply, sizeof(reply), scratch);
        if (last.replyLast && !groupKey()) return false;
        if (last.installPtk) {
            ptkInstalls++;
            memcpy(tk, s.ptk + 32, 16);
            pn = 0;                 // WMI_VDEV_INSTALL_KEY carries the counter for sending, and the driver says 0 there
            opd2515_wpa2::wpa2PtkIn(&s);
        }
        if (!last.replyLast) (void)groupKey();
        return last.sendReply;
    }
    void data(KeyAp &ap) { ap.takesData(++pn, tk); }
    bool hearsAll(const KeyAp &ap) const { return memcmp(gtk[ap.gtkIdx], ap.gtk, 16) == 0; }   // a broadcast of the access point
};

static void join(KeyAp &ap, KeySta &sta) {
    assert(sta.takes(ap.m1()));
    ap.takesM2(sta.reply);
    const Bytes number(ap.snonce, ap.snonce + 32);
    assert(sta.takes(ap.m1()));                                    // the answer got lost: the same one again
    ap.takesM2(sta.reply);
    assert(memcmp(ap.snonce, number.data(), 32) == 0);
    assert(sta.takes(ap.m3()));
    ap.takesM4();
    assert(sta.last.completed && sta.ptkInstalls == 1 && sta.hearsAll(ap));
    assert(!sta.last.replyLast);                                   // message 4 goes out in the clear, before the key is in
}

static void testKeyNotTwice() {
    KeyAp ap;
    KeySta sta;
    join(ap, sta);
    for (int i = 0; i < 1000; ++i) sta.data(ap);
    assert(ap.received == 1000);
    // The answer to message 3 got lost, or somebody repeats it: another one with a higher number. It is answered, but the key stays as it is.
    assert(sta.takes(ap.m3()));
    assert(sta.last.completed && !sta.last.installPtk && !sta.last.installGtk);
    const Bytes last = ap.m3();
    assert(sta.takes(last) && !sta.takes(last) && sta.last.repeated);   // exactly the same one: not even an answer
    for (int i = 0; i < 1000; ++i) sta.data(ap);
    assert(ap.tooOld == 0 && ap.received == 2000 && sta.ptkInstalls == 1 && sta.gtkInstalls == 1);
}

static void testNewKeys() {
    KeyAp ap;
    KeySta sta;
    join(ap, sta);
    uint8_t first[48], firstNonce[32];
    memcpy(first, sta.s.ptk, 48);
    memcpy(firstNonce, ap.snonce, 32);
    // A message 1 that does not come from the access point has no check sum. The keys in use stay in use.
    Bytes forged = ap.m1();
    memset(&forged[31], 0x77, 32);
    (void)sta.takes(forged);
    assert(memcmp(sta.s.ptk, first, 48) == 0);
    assert(sta.takes(ap.m3()) && sta.last.completed && !sta.last.installPtk);   // message 4 got lost, and the access point asks again
    assert(sta.takes(ap.g1(0x43)) && sta.last.installGtk && sta.last.replyLast);
    ap.takesG2();
    assert(sta.hearsAll(ap));
    // The access point changes all keys: new numbers on both sides, a new key, installed once
    memset(ap.anonce, 0xb1, 32);
    assert(sta.takes(ap.m1()));
    ap.takesM2(sta.reply);
    assert(memcmp(ap.snonce, firstNonce, 32) != 0);
    assert(sta.ptkInstalls == 1);
    assert(sta.takes(ap.m3()));
    ap.takesM4();
    assert(sta.last.installPtk && sta.ptkInstalls == 2 && memcmp(sta.s.ptk, first, 48) != 0);
    sta.data(ap);
    assert(ap.received == 1 && ap.tooOld == 0);
}

static void testGroupKeyThatFails() {
    KeyAp ap;
    KeySta sta;
    join(ap, sta);
    sta.gtkFailures = 1;                       // the firmware is busy with something else for longer than we wait
    bool answered = sta.takes(ap.g1(0x43));
    if (!answered) answered = sta.takes(ap.g1Again());
    assert(answered);
    ap.takesG2();
    assert(sta.hearsAll(ap));                  // answered too early, every broadcast would be lost until the next change: ARP, DHCP, mDNS
    // One without a readable group key
    Bytes empty = ap.message(0x1382, { 0xdd, 6, 0, 0x0f, 0xac, 9, 0, 0, 0xdd, 0, 0, 0, 0, 0, 0, 0 }, true);
    assert(!sta.takes(empty) && sta.last.noGroupKey && !sta.last.micFailed);
    Bytes plain = ap.message(0x0382, {}, true);
    assert(!sta.takes(plain) && sta.last.noGroupKey);
    // Only the key for the management frames, without the group key
    assert(!sta.takes(ap.message(0x1382, cat({ KeyAp::igtkKde(4, 0x81), { 0xdd, 0 } }), true)) && sta.last.noGroupKey && !sta.last.installIgtk);
    // A recorded one of before does not bring the old key back; the counter has eight bytes
    ap.counter = 0x1fd;
    KeyAp old = ap;
    const Bytes recorded = old.g1(0x55);
    assert(sta.takes(recorded));
    old.takesG2();
    assert(sta.takes(old.g1(0x66)));
    old.takesG2();
    assert(!sta.takes(recorded) && sta.last.repeated && sta.hearsAll(old));
    assert(old.counter == 0x1ff && sta.takes(old.g1(0x67)));       // 0x200
}

static void testWrongMessage3() {
    KeyAp ap;
    KeySta sta;
    assert(sta.takes(ap.m1()));
    ap.takesM2(sta.reply);
    Bytes other = ap.m3();
    other[31] ^= 1;                            // the nonce of another handshake
    ap.sign(other);
    assert(!sta.takes(other) && sta.last.otherNonce && sta.ptkInstalls == 0);
    assert(sta.takes(ap.m3()) && sta.ptkInstalls == 1);
}

static void testGroupKeysOfManagementAndTkip() {
    KeyAp ap;
    KeySta sta;
    assert(sta.takes(ap.m1()));
    ap.takesM2(sta.reply);
    // Both group keys in message 3, then the same message again, then a new key for the management frames only
    const Bytes both = cat({ KeyAp::kde(1, ap.gtk), KeyAp::igtkKde(4, 0x81), { 0xdd, 0 } });
    assert(sta.takes(ap.message(0x13ca, both, true)) && sta.igtkInstalls == 1 && sta.gtkInstalls == 1 && sta.s.igtkIpn[0] == 1);
    assert(sta.takes(ap.message(0x13ca, both, true)) && sta.igtkInstalls == 1 && sta.gtkInstalls == 1);
    const Bytes next = cat({ KeyAp::kde(1, ap.gtk), KeyAp::igtkKde(5, 0x82), { 0xdd, 0 } });
    assert(sta.takes(ap.message(0x1382, next, true)) && sta.igtkInstalls == 2 && sta.gtkInstalls == 1);
    const Bytes sameIndex = cat({ KeyAp::kde(1, ap.gtk), KeyAp::igtkKde(5, 0x83), { 0xdd, 0 } });
    assert(sta.takes(ap.message(0x1382, sameIndex, true)) && sta.igtkInstalls == 3);
    const Bytes otherIndex = cat({ KeyAp::kde(1, ap.gtk), KeyAp::igtkKde(4, 0x83), { 0xdd, 0 } });
    assert(sta.takes(ap.message(0x1382, otherIndex, true)) && sta.igtkInstalls == 4);
    // Only the last byte of a long group key (TKIP, 32 bytes) differs, or only its index: a key of its own both times
    uint8_t wide[32];
    memset(wide, 0x31, 32);
    assert(sta.takes(ap.message(0x1382, KeyAp::kde(2, wide, 32), true)) && sta.gtkInstalls == 2 && sta.s.gtkLen == 32);
    wide[31] ^= 1;
    assert(sta.takes(ap.message(0x1382, KeyAp::kde(2, wide, 32), true)) && sta.gtkInstalls == 3);
    assert(sta.takes(ap.message(0x1382, KeyAp::kde(1, wide, 32), true)) && sta.gtkInstalls == 4);
    assert(sta.takes(ap.message(0x1382, KeyAp::kde(1, wide, 32), true)) && sta.gtkInstalls == 4);
    assert(sta.takes(ap.message(0x1382, KeyAp::kde(1, wide, 16), true)) && sta.gtkInstalls == 5);   // the first half alone is another key
}

static void testForgedMessage1InBetween() {
    // Without a check sum anybody can send it, also with a number far ahead: it may not make later messages of the access point "old"
    KeyAp ap;
    KeySta sta;
    assert(sta.takes(ap.m1()));
    ap.takesM2(sta.reply);
    KeyAp other(0x77);
    other.counter = 1u << 20;
    KeyAp real = ap;
    (void)sta.takes(other.m1());
    // The nonce of message 1 was replaced, so message 3 does not fit: it is dropped, nothing else (wifiHandleEapolRx() stays in the join)
    assert(!sta.takes(real.m3()) && sta.last.micFailed && sta.ptkInstalls == 0);
    assert(sta.takes(real.m1()));                                 // should the access point begin again, all is well
    real.takesM2(sta.reply);
    assert(sta.takes(real.m3()) && sta.ptkInstalls == 1 && sta.hearsAll(real));
}

int main() {
    testKeyNotTwice();
    testNewKeys();
    testGroupKeyThatFails();
    testWrongMessage3();
    testGroupKeysOfManagementAndTkip();
    testForgedMessage1InBetween();
    puts("wifi_keys_host_test: ALL PASSED");
}
