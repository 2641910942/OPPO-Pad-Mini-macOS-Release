// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): the access point side of Wi-Fi (personal hotspot).
//
// Frames, client table and WPA2-PSK key handshakes (IEEE 802.11-2020), plus the firmware commands only an access point needs.
// Command layouts: wmi_unified.h / wmi_tlv_defs.h of OPPO's public driver tree. No kernel dependencies: the driver and
// tests/wifi_ap_host_test.cpp compile the same code.
//
// `Core` never touches hardware. Each call returns a `Step` that says what the caller must do; `tick()` is called until it
// returns an empty one. Everything here belongs to the Wi-Fi worker thread.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "Opd2515WifiDpProto.h"
#include "Opd2515WifiProto.h"
#include "Opd2515Wpa2.h"

namespace opd2515_ap {

using opd2515_wmi::makeTlvHdr;
using opd2515_wmi::RegRules;
using opd2515_wmi::rdLe16;
using opd2515_wmi::rdLe32;
using opd2515_wmi::wrLe16;
using opd2515_wmi::wrLe32;
using opd2515_wmi::wrWmiMac;
using opd2515_wpa2::rdBe16;
using opd2515_wpa2::wrBe16;

constexpr uint32_t kVdevId       = 2u;    // 0 is the station, 1 is AWDL
constexpr uint32_t kMaxClients   = 4u;    // the firmware was started with 16 peers; station and AWDL need up to 10, we ourselves 1
constexpr uint32_t kNobody       = 0xffu;
constexpr uint32_t kTxMax        = 512u;
constexpr uint32_t kRsnMax       = 64u;
constexpr uint16_t kBeaconTu     = 100u;
constexpr uint8_t  kDtimPeriod   = 2u;    // hostapd's default, which Android leaves alone
constexpr uint32_t kGoodbyeMs    = kBeaconTu * kDtimPeriod * 1024u / 1000u + 20u;   // how long a frame to everybody, or to a client that sleeps, may take
constexpr uint32_t kShortByeMs   = 20u;   // to one that is awake, or not there at all
constexpr uint32_t kAuthedMs     = 5000u; // authenticated but not associated
constexpr uint32_t kFirstRetryMs = 100u;  // key messages: hostapd's timing
constexpr uint32_t kRetryMs      = 1000u;
constexpr uint32_t kKeyTries     = 4u;
constexpr uint32_t kRepeatMs     = 1000u; // so long an association request counts as the last one again, and
constexpr uint32_t kRepeats      = 4u;    // is answered so often. Clients ask up to three times, 100 to 200 ms apart, if no answer came
constexpr uint32_t kCreateMs     = 250u;  // clients that the firmware creates: four at once, then one in this time. Its reorder queues
constexpr uint32_t kCreateBurst  = 4u;    // are taken in turn, so that each rests for some seconds before the hardware sees it again
constexpr uint32_t kSlowMs       = 700u;  // so long a client has its place for itself: enough for message 1 twice and its answer
constexpr uint32_t kFailedMs     = 5000u; // after a start that failed
constexpr uint32_t kFailures     = 3u;

// Reason and status codes, IEEE 802.11-2020 tables 9-49 and 9-50
constexpr uint16_t kReasonUnspecified   = 1u;
constexpr uint16_t kReasonAuthExpired   = 2u;
constexpr uint16_t kReasonLeaving       = 3u;
constexpr uint16_t kReasonInactive      = 4u;
constexpr uint16_t kReasonNotIn         = 7u;    // class 3 frame from a station that is not associated
constexpr uint16_t kReasonKeyTimeout    = 15u;
constexpr uint16_t kReasonGroupTimeout  = 16u;
constexpr uint16_t kReasonIeDifferent   = 17u;
constexpr uint16_t kStatusOk            = 0u;
constexpr uint16_t kStatusUnspecified   = 1u;
constexpr uint16_t kStatusAuthAlg       = 13u;
constexpr uint16_t kStatusAuthSequence  = 14u;
constexpr uint16_t kStatusFull          = 17u;
constexpr uint16_t kStatusRates         = 18u;
constexpr uint16_t kStatusPmfPolicy     = 31u;
constexpr uint16_t kStatusBadElement    = 40u;
constexpr uint16_t kStatusGroupCipher   = 41u;
constexpr uint16_t kStatusPairCipher    = 42u;
constexpr uint16_t kStatusAkm           = 43u;
constexpr uint16_t kStatusRsnVersion    = 44u;

inline bool sameMac(const uint8_t *a, const uint8_t *b) { return memcmp(a, b, 6u) == 0; }

// ---- Channel ----

enum ChannelWhy : uint8_t { kChanOk = 0, kChanUnknown, kChanRadar, kChanForbidden };

struct ApChannel {
    uint8_t  why;
    uint8_t  number;
    uint16_t mhz;
    uint16_t centre80;    // 0: 20 MHz only
    uint8_t  secondary;   // HT Operation: 1 above, 3 below, 0 none
};

// Radar channels (52-144) would need a radar detector before and during every transmission, which this driver lacks.
inline ApChannel apChannel(uint32_t mhz) {
    ApChannel c = { kChanUnknown, 0u, static_cast<uint16_t>(mhz), 0u, 0u };
    if (mhz >= 2412u && mhz <= 2472u && (mhz - 2407u) % 5u == 0u) {
        c.why = kChanOk;
        c.number = static_cast<uint8_t>((mhz - 2407u) / 5u);
        return c;
    }
    if ((mhz >= 5180u && mhz <= 5320u && (mhz - 5180u) % 20u == 0u) || (mhz >= 5500u && mhz <= 5720u && (mhz - 5500u) % 20u == 0u)) {
        c.number = static_cast<uint8_t>((mhz - 5000u) / 5u);
        c.why = mhz <= 5240u ? kChanOk : kChanRadar;
        if (c.why == kChanRadar) return c;
        c.centre80 = 5210u;
        c.secondary = ((mhz - 5180u) / 20u) % 2u == 0u ? 1u : 3u;
        return c;
    }
    if (mhz >= 5745u && mhz <= 5825u && (mhz - 5745u) % 20u == 0u) {
        c.why = kChanOk;
        c.number = static_cast<uint8_t>((mhz - 5000u) / 5u);
        if (mhz <= 5805u) {
            c.centre80 = 5775u;
            c.secondary = ((mhz - 5745u) / 20u) % 2u == 0u ? 1u : 3u;
        }
    }
    return c;
}

// The same, if this country lets an access point begin there. As long as its rules are not known: channels 1 to 11 and 36 to 48.
inline ApChannel allowedChannel(uint32_t mhz, const RegRules &rules) {
    ApChannel c = apChannel(mhz);
    if (c.why != kChanOk) return c;
    if (!(rules.count ? rules.mayBegin(mhz, 20u) : mhz <= 2462u || (mhz >= 5180u && mhz <= 5240u))) c.why = kChanForbidden;
    else if (c.centre80 && rules.count && !rules.mayBegin(c.centre80, 80u)) c.centre80 = c.secondary = 0u;
    return c;
}

// The one radio follows the station's channel. Without a link: `wanted`, or the first allowed one of 149, 36 and 6.
inline ApChannel pickChannel(bool stationUp, uint32_t stationMhz, uint32_t wantedMhz, const RegRules &rules) {
    if (stationUp && stationMhz) return rules.count ? allowedChannel(stationMhz, rules) : apChannel(stationMhz);
    if (wantedMhz) return allowedChannel(wantedMhz, rules);
    ApChannel c = allowedChannel(5745u, rules);
    if (c.why != kChanOk) c = allowedChannel(5180u, rules);
    return c.why == kChanOk ? c : allowedChannel(2437u, rules);
}

// Has the access point to leave the air? Wi-Fi was switched off in macOS, the station is on another channel now and there is one radio, or
// the tablet has come to a country with other rules.
inline bool mustLeave(bool radioOn, bool stationUp, uint32_t stationMhz, const ApChannel &now, const RegRules &rules) {
    if (!radioOn || (stationUp && stationMhz != now.mhz)) return true;
    return rules.count && !(now.centre80 ? rules.mayBegin(now.centre80, 80u) : rules.mayBegin(now.mhz, 20u));
}

// ---- What is wanted, and who else needs the radio ----

struct Wish {
    bool     want;
    uint32_t failures;
    uint64_t nextMs;      // not before

    void ask(bool on) { want = on; failures = 0u; nextMs = 0u; }
    void failed(uint64_t nowMs) {
        nextMs = nowMs + kFailedMs;
        if (++failures >= kFailures) want = false;
    }
    // The Wi-Fi processor was restarted, perhaps because of the hotspot, and be it one that was just starting. So it stays off until somebody asks
    // again, or it could go on like that without end. True: it was wanted.
    bool lost() {
        const bool was = want;
        ask(false);
        return was;
    }
};

// On another channel AirDrop would take the radio away from the clients again and again. So it has to stop for the hotspot, or its start is put
// off, and it gets back what it had once the hotspot is off the air, for whatever reason.
struct AwdlDebt {
    bool owed;

    bool mustStop(bool running, uint32_t mhz, uint32_t apMhz) {
        if (!running || mhz == apMhz) return false;
        owed = true;
        return true;
    }
    bool refuses(bool apUp, uint32_t mhz, uint32_t apMhz) {
        if (!apUp || mhz == apMhz) return false;
        owed = true;
        return true;
    }
    void stopped() { owed = false; }      // AirDrop itself was asked to stop
    // Start it now? Not during a scan or a join (`busy`): the hotspot may be on the air again right after it.
    bool back(bool apUp, bool busy) {
        if (!owed || apUp || busy) return false;
        owed = false;
        return true;
    }
};

// ---- Configuration ----

struct ApConfig {
    uint8_t   ssid[32];
    uint8_t   ssidLen;
    uint8_t   mac[6];
    uint8_t   pmk[32];
    uint8_t   maxClients;
    ApChannel chan;
    bool is5g() const { return chan.mhz >= 4900u; }
    bool wide() const { return chan.centre80 != 0u; }
};

// Name 1-32 bytes; passphrase 8-63 printable ASCII characters (IEEE 802.11-2020 J.4.1)
inline bool nameOk(uint32_t len) { return len >= 1u && len <= 32u; }
inline bool passOk(const char *pass, uint32_t len) {
    if (!pass || len < 8u || len > 63u) return false;
    for (uint32_t i = 0u; i < len; ++i) {
        if (pass[i] < 32 || pass[i] > 126) return false;
    }
    return true;
}

// `on <name> <passphrase> [MHz]`; name and passphrase may stand in double quotes
struct ApCommand {
    const char *name, *pass;
    uint32_t    nameLen, passLen, mhz;
};

inline bool nextWord(const char *&p, const char **word, uint32_t *len) {
    while (*p == ' ') ++p;
    const char end = *p == '"' ? '"' : ' ';
    if (end == '"') ++p;
    *word = p;
    while (*p && *p != end) ++p;
    *len = static_cast<uint32_t>(p - *word);
    if (end == '"') {
        if (*p != '"') return false;
        ++p;
        if (*p && *p != ' ') return false;
    }
    return *len != 0u;
}

inline bool parseOn(const char *p, ApCommand *c) {
    *c = {};
    if (!nextWord(p, &c->name, &c->nameLen) || !nextWord(p, &c->pass, &c->passLen)) return false;
    if (!nameOk(c->nameLen) || !passOk(c->pass, c->passLen)) return false;
    while (*p == ' ') ++p;
    for (; *p >= '0' && *p <= '9' && c->mhz < 10000u; ++p) c->mhz = c->mhz * 10u + static_cast<uint32_t>(*p - '0');
    while (*p == ' ') ++p;
    return *p == '\0' && (c->mhz == 0u || apChannel(c->mhz).why == kChanOk);
}

// Own address, stable across restarts: the station's with the locally administered bit set, and different from AWDL's
inline void apMac(const uint8_t station[6], const uint8_t awdl[6], uint8_t out[6]) {
    memcpy(out, station, 6u);
    out[0] = static_cast<uint8_t>((out[0] | 0x02u) & 0xfeu);
    for (uint8_t step = 0x10u; sameMac(out, station) || sameMac(out, awdl); step = static_cast<uint8_t>(step + 0x10u)) {
        out[0] = static_cast<uint8_t>(((station[0] | 0x02u) & 0xfeu) ^ step);
    }
}

// ---- Writing frames ----

struct Out {
    uint8_t *p;
    uint32_t cap;
    uint32_t n;
    bool     ok;
    Out(uint8_t *buf, uint32_t size) : p(buf), cap(size), n(0u), ok(buf != nullptr) {}
    void bytes(const void *src, uint32_t len) {
        if (!ok || cap - n < len) { ok = false; return; }
        if (len) memcpy(p + n, src, len);
        n += len;
    }
    void u8(uint8_t v) { bytes(&v, 1u); }
    void le16(uint16_t v) { uint8_t b[2]; wrLe16(b, v); bytes(b, 2u); }
    void be16(uint16_t v) { uint8_t b[2]; wrBe16(b, v); bytes(b, 2u); }
    void zero(uint32_t len) { for (uint32_t i = 0u; i < len; ++i) u8(0u); }
    void elem(uint8_t id, const void *body, uint8_t len) { u8(id); u8(len); bytes(body, len); }
    void header(uint8_t subtype, const uint8_t *da, const uint8_t *own) {   // sequence number 0: numberFrame()
        u8(subtype); u8(0u); le16(0u);
        bytes(da, 6u); bytes(own, 6u); bytes(own, 6u); le16(0u);
    }
    uint32_t done() const { return ok ? n : 0u; }
};

inline void numberFrame(uint8_t *frame, uint16_t seq) { wrLe16(frame + 22u, static_cast<uint16_t>((seq & 0x0fffu) << 4)); }

inline const uint8_t *legacyRates(bool is5g, uint32_t *count) {   // in 500 kbit/s, 0x80 = every client must know it
    static const uint8_t k5g[8]  = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
    static const uint8_t k2g[12] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 0x30, 0x48, 0x60, 0x6c };
    *count = is5g ? 8u : 12u;
    return is5g ? k5g : k2g;
}

inline void putRates(Out &o, const ApConfig &c) {
    uint32_t n = 0u;
    const uint8_t *r = legacyRates(c.is5g(), &n);
    o.elem(1u, r, 8u);
}

inline void putMoreRates(Out &o, const ApConfig &c) {
    uint32_t n = 0u;
    const uint8_t *r = legacyRates(c.is5g(), &n);
    if (n > 8u) o.elem(50u, r + 8u, static_cast<uint8_t>(n - 8u));
}

// WPA2-Personal, AES-CCMP only, 16 replay counters, no management frame protection
inline const uint8_t *ownRsn(uint32_t *len) {
    static const uint8_t k[22] = { 0x30, 20, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
                                   0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x0c, 0x00 };
    *len = sizeof(k);
    return k;
}

inline void putHt(Out &o, const ApConfig &c) {
    // Capabilities the station part of this driver announces for the same radio: LDPC, short guard interval, STBC, 2 streams
    uint8_t cap[26] = {};
    wrLe16(cap, c.wide() ? 0x01efu : 0x01adu);
    cap[2] = c.wide() ? 0x13u : 0x1bu;
    cap[3] = 0xffu;
    cap[4] = 0xffu;
    o.elem(45u, cap, sizeof(cap));
    uint8_t op[22] = {};
    op[0] = c.chan.number;
    op[1] = c.wide() ? static_cast<uint8_t>(c.chan.secondary | 0x04u) : 0u;
    o.elem(61u, op, sizeof(op));
}

inline void putVht(Out &o, const ApConfig &c) {
    if (!c.wide()) return;
    static const uint8_t cap[12] = { 0xb0, 0x01, 0x80, 0x31, 0xfa, 0xff, 0x0c, 0x03, 0xfa, 0xff, 0x0c, 0x03 };
    o.elem(191u, cap, sizeof(cap));
    const uint8_t op[5] = { 1u, static_cast<uint8_t>((c.chan.centre80 - 5000u) / 5u), 0u, 0xfcu, 0xffu };
    o.elem(192u, op, sizeof(op));
}

inline void putWmm(Out &o) {   // WMM specification 2.2.2, default parameters for clients: BE, BK, VI, VO
    static const uint8_t k[24] = { 0x00, 0x50, 0xf2, 0x02, 0x01, 0x01, 0x00, 0x00, 0x03, 0xa4, 0x00, 0x00,
                                   0x27, 0xa4, 0x00, 0x00, 0x42, 0x43, 0x5e, 0x00, 0x62, 0x32, 0x2f, 0x00 };
    o.elem(221u, k, sizeof(k));
}

inline uint16_t capabilityInfo(const ApConfig &c) {
    return static_cast<uint16_t>(0x0011u | (c.is5g() ? 0u : 0x0420u));   // ESS, privacy; 2.4 GHz: short preamble, short slot
}

// Beacon (da null) or probe response. `tim` gets the offset of the traffic indication map, which the firmware keeps up to date.
inline uint32_t buildBss(uint8_t *out, uint32_t cap, const ApConfig &c, const uint8_t *da, uint32_t *tim = nullptr) {
    static const uint8_t kAll[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    Out o(out, cap);
    o.header(da ? 0x50u : 0x80u, da ? da : kAll, c.mac);
    o.zero(8u);   // the hardware puts the time there
    o.le16(kBeaconTu);
    o.le16(capabilityInfo(c));
    o.elem(0u, c.ssid, c.ssidLen);
    putRates(o, c);
    if (!c.is5g()) o.elem(3u, &c.chan.number, 1u);
    if (tim) *tim = 0u;
    if (!da) {
        if (tim) *tim = o.n;
        const uint8_t t[4] = { 0u, kDtimPeriod, 0u, 0u };
        o.elem(5u, t, sizeof(t));
    }
    if (!c.is5g()) {
        const uint8_t erp = 0u;
        o.elem(42u, &erp, 1u);
    }
    putMoreRates(o, c);
    uint32_t rsnLen = 0u;
    const uint8_t *rsn = ownRsn(&rsnLen);
    o.bytes(rsn, rsnLen);
    putHt(o, c);
    putVht(o, c);
    putWmm(o);
    return o.done();
}

inline uint32_t buildAuthResp(uint8_t *out, uint32_t cap, const uint8_t own[6], const uint8_t da[6], uint16_t alg, uint16_t status) {
    Out o(out, cap);
    o.header(0xb0u, da, own);
    o.le16(alg); o.le16(2u); o.le16(status);
    return o.done();
}

inline uint32_t buildDeauth(uint8_t *out, uint32_t cap, const uint8_t own[6], const uint8_t da[6], uint16_t reason) {
    Out o(out, cap);
    o.header(0xc0u, da, own);
    o.le16(reason);
    return o.done();
}

// ---- Reading frames ----

struct Elem {
    uint8_t        id;
    uint8_t        len;
    const uint8_t *body;
};

struct ElemWalk {
    const uint8_t *p;
    uint32_t       left;
    bool           cut;    // the last element says it is longer than the frame
    ElemWalk(const uint8_t *ies, uint32_t len) : p(ies), left(len), cut(false) {}
    bool next(Elem *e) {
        if (left < 2u) { cut = cut || left != 0u; left = 0u; return false; }
        e->id = p[0];
        e->len = p[1];
        if (left - 2u < e->len) { cut = true; left = 0u; return false; }
        e->body = p + 2u;
        p += 2u + e->len;
        left -= 2u + e->len;
        return true;
    }
};

struct MgmtFrame {
    uint8_t        subtype;   // first byte of the frame
    const uint8_t *da, *sa, *bssid;
    const uint8_t *body;
    uint32_t       bodyLen;
};

inline bool readMgmt(const uint8_t *frm, uint32_t len, MgmtFrame *m) {
    if (!frm || len < 24u || (frm[0] & 0x0fu) != 0u) return false;   // version 0, management
    if (frm[1] & 0x40u) return false;                                // protected: nothing we agreed on
    const uint32_t hdr = (frm[1] & 0x80u) ? 28u : 24u;               // with the HT Control field
    if (len < hdr) return false;
    *m = { frm[0], frm + 4u, frm + 10u, frm + 16u, frm + hdr, len - hdr };
    return true;
}

// What a client told us in its association request
struct ClientCaps {
    uint16_t info;
    uint16_t listen;
    uint8_t  rates[16];
    uint8_t  numRates;
    bool     qos;
    bool     ht;
    bool     vht;
    uint16_t htInfo;
    uint8_t  ampdu;
    uint8_t  htMcs[2];
    uint32_t vhtInfo;
    uint16_t vhtRxMap;
    uint16_t vhtTxMap;
    uint8_t  rsn[kRsnMax];   // the whole element, the key handshake compares it
    uint8_t  rsnLen;
};

inline bool suite(const uint8_t *p, uint8_t type) { return p[0] == 0x00u && p[1] == 0x0fu && p[2] == 0xacu && p[3] == type; }

// IEEE 802.11-2020 9.4.2.24. A client names exactly one pairwise cipher and one key management method.
inline uint16_t checkClientRsn(const uint8_t *b, uint32_t len) {
    if (len < 2u) return kStatusBadElement;
    if (rdLe16(b) != 1u) return kStatusRsnVersion;
    if (len < 6u) return kStatusBadElement;
    if (!suite(b + 2u, 4u)) return kStatusGroupCipher;
    if (len < 8u) return kStatusBadElement;
    if (rdLe16(b + 6u) != 1u) return len < 8u + 4u ? kStatusBadElement : kStatusPairCipher;
    if (len < 14u) return kStatusBadElement;
    if (!suite(b + 8u, 4u)) return kStatusPairCipher;
    if (rdLe16(b + 12u) != 1u) return kStatusAkm;
    if (len < 18u) return kStatusBadElement;
    if (!suite(b + 14u, 2u)) return kStatusAkm;
    if (len >= 20u && (rdLe16(b + 18u) & 0x0040u)) return kStatusPmfPolicy;   // insists on protected management frames
    return kStatusOk;
}

// Body of an association (4 bytes fixed) or reassociation request (10 bytes). Returns the status code to answer with.
inline uint16_t readAssoc(const uint8_t *body, uint32_t len, bool again, const ApConfig &c, ClientCaps *caps, bool *cut) {
    memset(caps, 0, sizeof(*caps));
    *cut = false;
    const uint32_t fixed = again ? 10u : 4u;
    if (len < fixed) return kStatusUnspecified;
    caps->info = rdLe16(body);
    caps->listen = rdLe16(body + 2u);
    bool ssidOk = false, rsnSeen = false;
    uint16_t rsnStatus = kStatusBadElement;
    uint32_t ourCount = 0u;
    const uint8_t *ours = legacyRates(c.is5g(), &ourCount);
    ElemWalk w(body + fixed, len - fixed);
    Elem e;
    while (w.next(&e)) {
        switch (e.id) {
        case 0u:
            ssidOk = e.len == c.ssidLen && memcmp(e.body, c.ssid, e.len) == 0;
            break;
        case 1u:
        case 50u:
            for (uint32_t i = 0u; i < e.len; ++i) {
                for (uint32_t k = 0u; k < ourCount; ++k) {
                    if ((ours[k] & 0x7fu) != (e.body[i] & 0x7fu)) continue;
                    bool have = false;
                    for (uint32_t h = 0u; h < caps->numRates; ++h) have = have || caps->rates[h] == ours[k];
                    if (!have && caps->numRates < sizeof(caps->rates)) caps->rates[caps->numRates++] = ours[k];
                }
            }
            break;
        case 45u:
            if (e.len < 26u) break;
            caps->ht = true;
            caps->htInfo = rdLe16(e.body);
            caps->ampdu = e.body[2];
            caps->htMcs[0] = e.body[3];
            caps->htMcs[1] = e.body[4];
            break;
        case 48u:
            if (rsnSeen) break;
            rsnSeen = true;
            rsnStatus = e.len + 2u > kRsnMax ? kStatusBadElement : checkClientRsn(e.body, e.len);
            if (rsnStatus == kStatusOk) {
                caps->rsnLen = static_cast<uint8_t>(e.len + 2u);
                memcpy(caps->rsn, e.body - 2, caps->rsnLen);
            }
            break;
        case 191u:
            if (e.len < 12u || !c.wide()) break;
            caps->vht = true;
            caps->vhtInfo = rdLe32(e.body);
            caps->vhtRxMap = rdLe16(e.body + 4u);
            caps->vhtTxMap = rdLe16(e.body + 8u);
            break;
        case 221u:   // WMM information element
            if (e.len >= 7u && e.body[0] == 0x00u && e.body[1] == 0x50u && e.body[2] == 0xf2u && e.body[3] == 0x02u) caps->qos = true;
            break;
        default:
            break;
        }
    }
    *cut = w.cut;
    if (!ssidOk) return kStatusUnspecified;
    for (uint32_t k = 0u; k < ourCount; ++k) {
        if (!(ours[k] & 0x80u)) continue;
        bool have = false;
        for (uint32_t h = 0u; h < caps->numRates; ++h) have = have || caps->rates[h] == ours[k];
        if (!have) return kStatusRates;
    }
    if (rsnStatus != kStatusOk) return rsnStatus;
    if (!caps->qos) caps->ht = false;          // 802.11n and later only with QoS
    if (caps->ht && caps->htMcs[0] == 0u) caps->ht = false;
    if (!caps->ht || (caps->vhtRxMap & 3u) == 3u || (caps->vhtTxMap & 3u) == 3u) caps->vht = false;
    return kStatusOk;
}

inline uint32_t buildAssocResp(uint8_t *out, uint32_t cap, const ApConfig &c, const uint8_t da[6], bool again,
                               uint16_t status, uint16_t aid, const ClientCaps &k) {
    Out o(out, cap);
    o.header(again ? 0x30u : 0x10u, da, c.mac);
    o.le16(capabilityInfo(c));
    o.le16(status);
    o.le16(status == kStatusOk ? static_cast<uint16_t>(aid | 0xc000u) : 0u);
    putRates(o, c);
    putMoreRates(o, c);
    if (status == kStatusOk) {
        if (k.ht) putHt(o, c);
        if (k.vht) putVht(o, c);
        if (k.qos) putWmm(o);
    }
    return o.done();
}

// ---- Key messages (IEEE 802.11-2020 12.7), offsets inside the Ethernet frame ----

constexpr uint32_t kEth        = 14u;
constexpr uint32_t kKeyInfoAt  = kEth + 5u;
constexpr uint32_t kReplayAt   = kEth + 9u;
constexpr uint32_t kNonceAt    = kEth + 17u;
constexpr uint32_t kMicAt      = kEth + 81u;
constexpr uint32_t kDataLenAt  = kEth + 97u;
constexpr uint32_t kDataAt     = kEth + 99u;

inline void wrBe64(uint8_t *p, uint64_t v) { for (int i = 7; i >= 0; --i) { p[i] = static_cast<uint8_t>(v); v >>= 8; } }
inline uint64_t rdBe64(const uint8_t *p) { uint64_t v = 0u; for (int i = 0; i < 8; ++i) v = (v << 8) | p[i]; return v; }

inline bool sameSecret(const uint8_t *a, const uint8_t *b, uint32_t len) {
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < len; ++i) diff = static_cast<uint8_t>(diff | (a[i] ^ b[i]));
    return diff == 0u;
}

struct KeyMessage {
    uint16_t info;
    uint16_t keyLen;
    uint64_t replay;
    const uint8_t *nonce;   // may be null
    const uint8_t *plain;   // key data before encryption, may be null
    uint32_t plainLen;
};

// `ptk` null: no check sum. Key data are padded and wrapped with the key encryption key. `scratch` holds the padded text.
inline uint32_t buildKeyMessage(uint8_t *out, uint32_t cap, const uint8_t da[6], const uint8_t sa[6], const KeyMessage &m,
                                const uint8_t *ptk, uint8_t scratch[96]) {
    uint32_t dataLen = 0u;
    if (m.plain && m.plainLen) {
        uint32_t n = m.plainLen;
        if (!ptk || n > 80u) return 0u;
        memcpy(scratch, m.plain, n);
        if (n < 16u || n % 8u) {
            scratch[n++] = 0xddu;
            while (n < 16u || n % 8u) scratch[n++] = 0u;
        }
        dataLen = n + 8u;
        if (cap < kDataAt + dataLen || !opd2515_wpa2::aesKeyWrap(ptk + 16u, scratch, n, out + kDataAt)) return 0u;
    }
    if (cap < kDataAt + dataLen) return 0u;
    memset(out, 0, kDataAt);
    memcpy(out, da, 6u);
    memcpy(out + 6u, sa, 6u);
    wrBe16(out + 12u, 0x888eu);
    out[kEth] = 2u;                 // 802.1X-2004
    out[kEth + 1u] = 3u;            // EAPOL-Key
    wrBe16(out + kEth + 2u, static_cast<uint16_t>(95u + dataLen));
    out[kEth + 4u] = 2u;            // RSN key descriptor
    wrBe16(out + kKeyInfoAt, m.info);
    wrBe16(out + kKeyInfoAt + 2u, m.keyLen);
    wrBe64(out + kReplayAt, m.replay);
    if (m.nonce) memcpy(out + kNonceAt, m.nonce, 32u);
    wrBe16(out + kDataLenAt, static_cast<uint16_t>(dataLen));
    if (ptk) {
        uint8_t mic[16];
        opd2515_wpa2::computeEapolMic(opd2515_wpa2::kRsnAkmPsk, ptk, out + kEth, 99u + dataLen, mic);
        memcpy(out + kMicAt, mic, 16u);
    }
    return kDataAt + dataLen;
}

constexpr uint16_t kInfoM1 = 0x008au;   // pairwise, ack; HMAC-SHA1 check sum and AES key wrap (version 2)
constexpr uint16_t kInfoM3 = 0x13cau;   // + install, check sum, secure, encrypted key data
constexpr uint16_t kInfoG1 = 0x1382u;

inline uint32_t gtkKde(uint8_t out[24], const uint8_t gtk[16], uint8_t idx) {
    const uint8_t head[8] = { 0xddu, 22u, 0x00u, 0x0fu, 0xacu, 0x01u, static_cast<uint8_t>(idx & 3u), 0u };
    memcpy(out, head, 8u);
    memcpy(out + 8u, gtk, 16u);
    return 24u;
}

// ---- Clients ----

enum ClientState : uint8_t { kFree = 0, kAuthed, kJoining, kWaitM2, kWaitM4, kUp };

struct Client {
    uint8_t    state;
    uint8_t    mac[6];
    bool       fwPeer;      // the firmware knows it
    bool       again;       // reassociation
    bool       gone;        // the firmware says so
    bool       gtkPending;  // group handshake: answer still missing
    uint8_t    tries;       // key messages sent in this stage
    uint8_t    repeats;     // association requests answered again
    uint64_t   assocMs;     // when it got into the firmware
    uint64_t   deadlineMs;
    uint64_t   replay;      // counter of the last message to it
    uint64_t   replayFirst; // of this stage
    uint8_t    anonce[32];
    uint8_t    ptk[48];
    ClientCaps caps;
};

struct ApStats {   // a frame that is not used is counted once, where it is dropped
    uint32_t probes, probesOther, auths, assocs, refused, joined, left, expired, cutTails;
    uint32_t dropMalformed, dropNotOurs, dropUnused, dropSelf, dropStranger, tableFull;
    uint32_t eapolMalformed, eapolStranger, eapolState, eapolReplay, eapolMic, eapolElement, eapolOther;
    uint32_t keyTimeouts, groupTimeouts, rekeys, peerFails, strangersTold;
    uint32_t assocRepeats, dropRepeats, dropCreates, gtkFails, pushedOut, gaveWay;
    uint16_t lastStatus;
};

// A data frame that only an associated client may send (class 3, 802.11-2020 11.3.2), to the hotspot. Not one that access points pass on.
inline bool isClientData(uint16_t control, const uint8_t to[6], const uint8_t from[6], const uint8_t own[6]) {
    return (control & 0x030cu) == 0x0108u && sameMac(to, own) && !(from[0] & 1u) && !sameMac(from, own);
}

// Whom to tell that they are not in. The stock driver tells an address once and remembers five (wma_rx_invalid_peer_ind). Here the
// answer is repeated, later and later, because nobody else would tell a client that missed it; and when many addresses come at once,
// which only somebody who makes them up does, most get no answer.
struct Strangers {
    static constexpr uint32_t kCount = 8u, kFirstMs = 1000u, kMostMs = 64000u;
    struct Entry { uint8_t mac[6]; uint8_t told; uint64_t nextMs; };
    Entry    e[kCount];
    uint32_t held, crowded;

    bool tell(const uint8_t mac[6], uint64_t nowMs) {
        Entry *use = nullptr;
        for (Entry &x : e) {
            if (x.told && sameMac(x.mac, mac)) {
                if (nowMs < x.nextMs) { held++; return false; }
                if (nowMs >= x.nextMs + kMostMs) x.told = 0u;   // that was another time
                use = &x;
                break;
            }
            if (nowMs >= x.nextMs && (!use || x.nextMs < use->nextMs)) use = &x;
        }
        if (!use) { crowded++; return false; }
        if (!sameMac(use->mac, mac)) { memcpy(use->mac, mac, 6u); use->told = 0u; }
        const uint32_t wait = use->told < 6u ? kFirstMs << use->told : kMostMs;
        if (use->told < 0xffu) use->told++;
        use->nextMs = nowMs + wait;
        return true;
    }
};

struct Step {
    // In this order: send tx[0..txLen), delete the firmware's peer `mac`, create it (then peerReady), install keys
    uint8_t  who;
    uint8_t  mac[6];
    bool     sendMgmt;
    bool     sendEapol;
    bool     dropPeer;
    bool     addPeer;
    bool     installPtk;    // Core::clients[who].ptk + 32, then authorise the client
    bool     installGtk;    // Core::gtk, Core::gtkIdx (then gtkReady)
    uint32_t txLen;
    uint32_t waitMs;        // so long the frame may take before dropPeer, which would throw it away
    bool any() const { return sendMgmt || sendEapol || dropPeer || addPeer || installPtk || installGtk; }
};

// What the firmware answers about one of its clients: created, associated, deleted. The worker waits only so long; an answer that comes later
// must not count for the client asked about next, so it is told apart by the address. The stock driver compares it for deletions only
// (wma_peer_delete_handler), so an answer that names nobody is taken for the one that is waited for.
struct PeerAnswer {
    uint8_t  mac[6];
    volatile bool     got;
    volatile uint32_t status;
    uint32_t others;     // answers about somebody else

    void ask(const uint8_t about[6]) {
        memcpy(mac, about, 6u);
        status = 0xffu;
        got = false;
    }
    // An event with its TLV header: +0x04 interface, +0x08 address, +0x10 status (0 = done), which the answer to a deletion does not have
    void take(const uint8_t *event, uint32_t len, bool hasStatus) {
        static const uint8_t kNobodyNamed[6] = {};
        if (len < (hasStatus ? 0x14u : 0x0eu) || (!sameMac(event + 0x08u, mac) && !sameMac(event + 0x08u, kNobodyNamed))) {
            others = others + 1u;
            return;
        }
        status = hasStatus ? rdLe32(event + 0x10u) : 0u;
        got = true;
    }
    bool ok() const { return got && status == 0u; }
};

// The firmware's answer to a key, wmi_vdev_install_key_complete_event_fixed_param of wmi_unified.h with its TLV header: +0x04 interface,
// +0x08 address, +0x10 key index, +0x14 flags, +0x18 status (0 = done). The station waits for its own ones elsewhere.
struct KeyAnswer {
    volatile bool     got;
    volatile uint32_t status;
    uint32_t cut;        // too short to have a status: not an answer

    void ask() {
        status = 0xffu;
        got = false;
    }
    // True: it was about a key of the hotspot, and nobody else may take it for theirs
    bool take(const uint8_t *event, uint32_t len) {
        if (len < 0x08u || rdLe32(event + 0x04u) != kVdevId) return false;
        if (len < 0x1cu) {
            cut = cut + 1u;
            return true;
        }
        status = rdLe32(event + 0x18u);
        got = true;
        return true;
    }
    bool ok() const { return got && status == 0u; }
};

// One turn of the worker: the frames that waited when it began, until one thing has been done for which the firmware had to answer: a client
// created or deleted, a key installed. While the worker waits for that, more frames come in; stations that keep asking, and those that never
// finish, would otherwise hold it here, and the rest of its work would stand still meanwhile.
struct Turn {
    uint32_t frames;
    bool     waited;
    bool frame() {        // one more?
        if (waited || frames == 0u) return false;
        --frames;
        return true;
    }
    void did(const Step &s) { waited = waited || s.addPeer || s.dropPeer || s.installPtk || s.installGtk; }
};

typedef void (*RandomFn)(void *out, size_t len);

struct Core {
    ApConfig cfg;
    Client   clients[kMaxClients];
    ApStats  stats;
    RandomFn random;
    uint8_t  gtk[16];
    uint8_t  gtkIdx;       // 1 or 2; 0: not running
    uint8_t  nextGtk[16];
    bool     rekeying;
    bool     rekeyWanted;
    bool     broken;       // the firmware takes no group key: the hotspot must begin anew
    uint8_t  gtkTries;
    uint64_t gtkMs;        // no change of the group key before
    uint64_t createMs;     // the clients created so far have used up the time until then
    uint8_t  tx[kTxMax];
    uint8_t  plain[96];
    uint8_t  scratch[512];

    void start(const ApConfig &c, RandomFn rnd) {
        memset(static_cast<void *>(this), 0, sizeof(*this));
        cfg = c;
        if (cfg.maxClients == 0u || cfg.maxClients > kMaxClients) cfg.maxClients = kMaxClients;
        random = rnd;
        random(gtk, sizeof(gtk));
        gtkIdx = 1u;
    }

    void stop() {   // forget every secret
        const ApStats keep = stats;
        memset(static_cast<void *>(this), 0, sizeof(*this));
        stats = keep;
    }

    uint32_t find(const uint8_t mac[6]) const {
        for (uint32_t i = 0u; i < kMaxClients; ++i) {
            if (clients[i].state != kFree && sameMac(clients[i].mac, mac)) return i;
        }
        return kNobody;
    }

    uint32_t count(uint8_t atLeast) const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxClients; ++i) n += clients[i].state >= atLeast ? 1u : 0u;
        return n;
    }

    // Management frame for our address or for everybody. `probeAnswers`: the firmware left the probe requests to us.
    Step onMgmt(const uint8_t *frm, uint32_t len, uint64_t nowMs) {
        Step s = {};
        s.who = kNobody;
        MgmtFrame m;
        if (!readMgmt(frm, len, &m)) { stats.dropMalformed++; return s; }
        if ((m.sa[0] & 1u) || sameMac(m.sa, cfg.mac)) { stats.dropSelf++; return s; }
        if (m.subtype == 0x40u) return onProbe(m);
        if (!sameMac(m.da, cfg.mac) || !sameMac(m.bssid, cfg.mac)) { stats.dropNotOurs++; return s; }
        switch (m.subtype) {
        case 0xb0u: return onAuth(m, nowMs);
        case 0x00u: return onAssoc(m, false, nowMs);
        case 0x20u: return onAssoc(m, true, nowMs);
        case 0xa0u:
        case 0xc0u: {
            if (m.bodyLen < 2u) { stats.dropMalformed++; return s; }
            const uint32_t i = find(m.sa);
            if (i == kNobody) { stats.dropStranger++; return s; }
            stats.left++;
            remove(i, &s);
            return s;
        }
        default:
            stats.dropUnused++;
            return s;
        }
    }

    // The firmware's answer to addPeer: association response, then the key handshake starts with the next tick()
    Step peerReady(uint32_t i, bool ok, uint64_t nowMs) {
        Step s = {};
        s.who = kNobody;
        if (i >= kMaxClients || clients[i].state != kJoining) return s;
        Client &c = clients[i];
        c.fwPeer = ok;
        if (!ok) stats.peerFails++;
        s.txLen = buildAssocResp(tx, sizeof(tx), cfg, c.mac, c.again, ok ? kStatusOk : kStatusFull, static_cast<uint16_t>(i + 1u), c.caps);
        s.sendMgmt = s.txLen != 0u;
        s.who = static_cast<uint8_t>(i);
        memcpy(s.mac, c.mac, 6u);
        if (!ok) { memset(&c, 0, sizeof(c)); return s; }
        stats.assocs++;
        random(c.anonce, sizeof(c.anonce));
        c.assocMs = nowMs;
        enter(c, kWaitM2, nowMs);
        return s;
    }

    // The firmware's answer to installGtk. Without a good one the key may be in or not. It is never installed a second time, that would begin its
    // packet numbers again; the clients get another new one instead, because the one who left may still read what is sent to everybody.
    void gtkReady(bool ok, uint64_t nowMs) {
        if (ok) { gtkTries = 0u; return; }
        stats.gtkFails++;
        rekeyWanted = true;
        gtkMs = nowMs + kFirstRetryMs;
        broken = ++gtkTries >= kKeyTries;
    }

    // The firmware has lost a client. Only noted, the next tick() throws it out: the event may come while the worker waits for another answer. If the
    // firmware does not have it (yet), the event was about its last time here. False: nobody of ours.
    bool lost(const uint8_t mac[6]) {
        const uint32_t i = find(mac);
        if (i == kNobody) return false;
        clients[i].gone = clients[i].fwPeer;
        return true;
    }

    // The station or AirDrop is about to create this address, and the firmware knows an address only once. So a client that has it must go first.
    Step yield(const uint8_t mac[6]) {
        Step s = {};
        s.who = kNobody;
        const uint32_t i = find(mac);
        if (i == kNobody) return s;
        stats.gaveWay++;
        remove(i, &s);
        return s;
    }

    // Ethernet frame of type 0x888e that came in on our interface
    Step onEapol(const uint8_t *eth, uint32_t len, uint64_t nowMs) {
        Step s = {};
        s.who = kNobody;
        if (!eth || len < kEth + 4u || rdBe16(eth + 12u) != 0x888eu) { stats.eapolMalformed++; return s; }
        const uint32_t i = find(eth + 6u);
        if (i == kNobody || !sameMac(eth, cfg.mac)) { stats.eapolStranger++; return s; }
        if (eth[kEth + 1u] != 3u) { stats.eapolOther++; return s; }
        const uint32_t body = rdBe16(eth + kEth + 2u);
        if (body < 95u || body > len - kEth - 4u || body + 4u > sizeof(scratch)) { stats.eapolMalformed++; return s; }
        const uint32_t dataLen = rdBe16(eth + kDataLenAt);
        if (dataLen > body - 95u) { stats.eapolMalformed++; return s; }
        const uint16_t info = rdBe16(eth + kKeyInfoAt);
        // An answer: check sum, no acknowledge request, neither error nor request; version 2; RSN descriptor
        if (eth[kEth + 4u] != 2u || (info & 0x0007u) != 2u || (info & 0x0d80u) != 0x0100u) { stats.eapolOther++; return s; }
        Client &c = clients[i];
        const uint64_t replay = rdBe64(eth + kReplayAt);
        s.who = static_cast<uint8_t>(i);
        memcpy(s.mac, c.mac, 6u);
        const bool pairwise = (info & 0x0008u) != 0u;
        const bool wanted = pairwise ? (dataLen ? c.state == kWaitM2 : c.state == kWaitM4) : (c.state == kUp && c.gtkPending);
        if (!wanted) { stats.eapolState++; return s; }
        if (c.tries == 0u || replay < c.replayFirst || replay > c.replay) { stats.eapolReplay++; return s; }
        if (pairwise && dataLen) return onM2(i, eth, body, dataLen, nowMs, s);
        if (!checkMic(eth, body, c.ptk)) { stats.eapolMic++; return s; }
        if (!pairwise) {
            c.gtkPending = false;
            return s;   // tick() installs the key once nobody is missing
        }
        c.state = kUp;
        c.tries = 0u;
        c.deadlineMs = 0u;
        stats.joined++;
        s.installPtk = true;
        return s;
    }

    // Everything that is due by now, one step per call
    Step tick(uint64_t nowMs) {
        Step s = {};
        s.who = kNobody;
        for (uint32_t i = 0u; i < kMaxClients; ++i) {
            Client &c = clients[i];
            if (c.gone) return kick(i, kReasonInactive);
            const bool keys = c.state == kWaitM2 || c.state == kWaitM4 || (c.state == kUp && c.gtkPending);
            if (c.state == kFree || c.state == kJoining || (c.state == kUp && !c.gtkPending) || nowMs < c.deadlineMs) continue;
            if (!keys) { stats.expired++; return kick(i, kReasonAuthExpired); }
            if (c.tries >= kKeyTries) {
                const bool group = c.state == kUp;
                if (group) stats.groupTimeouts++;
                else stats.keyTimeouts++;
                return kick(i, group ? kReasonGroupTimeout : kReasonKeyTimeout);
            }
            c.replay++;
            if (c.tries == 0u) c.replayFirst = c.replay;
            c.tries++;
            c.deadlineMs = nowMs + (c.tries == 1u && c.state != kUp ? kFirstRetryMs : kRetryMs);
            s.txLen = keyMessage(c);
            s.sendEapol = s.txLen != 0u;
            s.who = static_cast<uint8_t>(i);
            memcpy(s.mac, c.mac, 6u);
            return s;
        }
        return rekey(nowMs, s);
    }

    // Throw a client out: the firmware lost it (reason 4), its keys could not be installed, a handshake failed. Only one that is in may be asleep.
    Step kick(uint32_t i, uint16_t reason) {
        Step s = {};
        s.who = kNobody;
        if (i >= kMaxClients || clients[i].state == kFree) return s;
        s.txLen = buildDeauth(tx, sizeof(tx), cfg.mac, clients[i].mac, reason);
        s.sendMgmt = s.txLen != 0u;
        s.waitMs = clients[i].state == kUp && !clients[i].gone ? kGoodbyeMs : kShortByeMs;
        remove(i, &s);
        return s;
    }

    // Data from an address that is not in: it believes so from an earlier time. Nothing here changes, it only gets told.
    Step onStranger(const uint8_t mac[6]) {
        Step s = {};
        s.who = kNobody;
        if (find(mac) != kNobody || (mac[0] & 1u)) return s;
        s.txLen = buildDeauth(tx, sizeof(tx), cfg.mac, mac, kReasonNotIn);
        s.sendMgmt = s.txLen != 0u;
        memcpy(s.mac, mac, 6u);
        stats.strangersTold++;
        return s;
    }

    // The hotspot ends: until nobody is left, the next client to say goodbye to. Each by its own address, which it acknowledges and which waits for it
    // while it sleeps. A frame to everybody goes out only after the next DTIM beacon and is never repeated; a client that misses it believes for minutes
    // that it is still in, above all if the hotspot comes back under the same address.
    Step goodbye() {
        for (uint32_t i = 0u; i < kMaxClients; ++i) {
            if (clients[i].state != kFree) return kick(i, kReasonLeaving);
        }
        return Step{};
    }

private:
    static void enter(Client &c, uint8_t state, uint64_t nowMs) {
        c.state = state;
        c.tries = 0u;
        c.deadlineMs = nowMs;
    }

    void remove(uint32_t i, Step *s) {
        Client &c = clients[i];
        s->who = static_cast<uint8_t>(i);
        memcpy(s->mac, c.mac, 6u);
        s->dropPeer = c.fwPeer;
        if (c.state >= kWaitM4) rekeyWanted = true;   // it knows the group key
        memset(&c, 0, sizeof(c));
    }

    Step onProbe(const MgmtFrame &m) {
        Step s = {};
        s.who = kNobody;
        const bool all = m.da[0] == 0xffu && m.bssid[0] == 0xffu;
        if (!all && !sameMac(m.da, cfg.mac) && !sameMac(m.bssid, cfg.mac)) { stats.probesOther++; return s; }
        ElemWalk w(m.body, m.bodyLen);
        Elem e;
        bool wanted = false;
        while (w.next(&e)) {
            if (e.id == 0u) wanted = e.len == 0u || (e.len == cfg.ssidLen && memcmp(e.body, cfg.ssid, e.len) == 0);
            if (e.id == 3u && e.len == 1u && e.body[0] != cfg.chan.number) { wanted = false; break; }   // meant for another channel
        }
        if (!wanted) { stats.probesOther++; return s; }
        stats.probes++;
        s.txLen = buildBss(tx, sizeof(tx), cfg, m.sa);
        s.sendMgmt = s.txLen != 0u;
        return s;
    }

    Step onAuth(const MgmtFrame &m, uint64_t nowMs) {
        Step s = {};
        s.who = kNobody;
        if (m.bodyLen < 6u) { stats.dropMalformed++; return s; }
        const uint16_t alg = rdLe16(m.body), seq = rdLe16(m.body + 2u);
        uint16_t status = alg != 0u ? kStatusAuthAlg : (seq != 1u ? kStatusAuthSequence : kStatusOk);
        uint32_t i = find(m.sa);
        if (status == kStatusOk && i == kNobody) {
            i = freeSlot(nowMs);
            if (i == kNobody) {
                stats.tableFull++;
                status = kStatusFull;
            } else {
                if (clients[i].state == kWaitM2) {
                    stats.pushedOut++;
                    remove(i, &s);
                }
                Client &c = clients[i];
                memset(&c, 0, sizeof(c));
                memcpy(c.mac, m.sa, 6u);
                c.state = kAuthed;
            }
        }
        // A client that is already in may have restarted: it stays until it associates again
        if (status == kStatusOk && clients[i].state == kAuthed) clients[i].deadlineMs = nowMs + kAuthedMs;
        if (status == kStatusOk) stats.auths++;
        else stats.refused++;
        stats.lastStatus = status;
        s.txLen = buildAuthResp(tx, sizeof(tx), cfg.mac, m.sa, alg, status);
        s.sendMgmt = s.txLen != 0u;
        return s;
    }

    // An empty one, or that of the oldest who only said hello, or of the oldest who had time to answer message 1 and did not: whoever makes up
    // addresses, or does not know the passphrase, cannot keep the others out. Once message 2 was good, nobody is pushed out.
    uint32_t freeSlot(uint64_t nowMs) const {
        uint32_t hello = kNobody, slow = kNobody;
        for (uint32_t i = 0u; i < cfg.maxClients; ++i) {
            const Client &c = clients[i];
            if (c.state == kFree) return i;
            if (c.state == kAuthed && (hello == kNobody || c.deadlineMs < clients[hello].deadlineMs)) hello = i;
            if (c.state == kWaitM2 && nowMs >= c.assocMs + kSlowMs && (slow == kNobody || c.assocMs < clients[slow].assocMs)) slow = i;
        }
        return hello != kNobody ? hello : slow;
    }

    Step onAssoc(const MgmtFrame &m, bool again, uint64_t nowMs) {
        Step s = {};
        s.who = kNobody;
        const uint32_t i = find(m.sa);
        if (i == kNobody) {   // not authenticated
            stats.dropStranger++;
            s.txLen = buildDeauth(tx, sizeof(tx), cfg.mac, m.sa, 9u);
            s.sendMgmt = s.txLen != 0u;
            return s;
        }
        Client &c = clients[i];
        if (c.state == kJoining) { stats.dropUnused++; return s; }
        ClientCaps &caps = *reinterpret_cast<ClientCaps *>(scratchCaps());
        bool cut = false;
        const uint16_t status = readAssoc(m.body, m.bodyLen, again, cfg, &caps, &cut);
        if (cut) stats.cutTails++;   // used all the same: what came before it decides
        if (status != kStatusOk) {
            stats.refused++;
            stats.lastStatus = status;
            s.txLen = buildAssocResp(tx, sizeof(tx), cfg, m.sa, again, status, 0u, caps);
            s.sendMgmt = s.txLen != 0u;
            return s;
        }
        if (c.state == kWaitM2 && nowMs < c.assocMs + kRepeatMs) return onRepeat(i, caps, again, nowMs);
        if (!mayCreate(nowMs)) { stats.dropCreates++; return s; }   // it asks again
        s.who = static_cast<uint8_t>(i);
        memcpy(s.mac, c.mac, 6u);
        s.dropPeer = c.fwPeer;      // it comes back with new abilities and without keys
        s.addPeer = true;
        if (c.state >= kWaitM4) rekeyWanted = true;
        const uint64_t replay = c.replay;
        memset(&c, 0, sizeof(c));
        memcpy(c.mac, s.mac, 6u);
        c.replay = replay;
        c.again = again;
        memcpy(&c.caps, &caps, sizeof(caps));
        c.state = kJoining;
        c.deadlineMs = nowMs;
        return s;
    }

    // The same request once more: our answer got lost. The firmware knows the client already, so the answer is enough, and message 1 after it.
    Step onRepeat(uint32_t i, const ClientCaps &caps, bool again, uint64_t nowMs) {
        Step s = {};
        s.who = kNobody;
        Client &c = clients[i];
        if (c.repeats >= kRepeats || memcmp(&c.caps, &caps, sizeof(caps)) != 0) { stats.dropRepeats++; return s; }
        c.repeats++;
        stats.assocRepeats++;
        c.deadlineMs = nowMs;
        if (c.tries > 1u) c.tries = 1u;   // the messages sent so far found nobody; an answer to one of them is still good
        s.txLen = buildAssocResp(tx, sizeof(tx), cfg, c.mac, again, kStatusOk, static_cast<uint16_t>(i + 1u), c.caps);
        s.sendMgmt = s.txLen != 0u;
        s.who = static_cast<uint8_t>(i);
        memcpy(s.mac, c.mac, 6u);
        return s;
    }

    bool mayCreate(uint64_t nowMs) {
        if (createMs < nowMs) createMs = nowMs;
        if (createMs - nowMs > (kCreateBurst - 1u) * kCreateMs) return false;
        createMs += kCreateMs;
        return true;
    }

    uint8_t *scratchCaps() {
        static_assert(sizeof(ClientCaps) <= sizeof(scratch) && alignof(ClientCaps) <= 4u, "scratch holds a ClientCaps");
        return scratch + ((4u - (reinterpret_cast<uintptr_t>(scratch) & 3u)) & 3u);
    }

    bool checkMic(const uint8_t *eth, uint32_t body, const uint8_t *ptk) {
        uint8_t mic[16];
        memcpy(scratch, eth + kEth, body + 4u);
        memset(scratch + (kMicAt - kEth), 0, 16u);
        opd2515_wpa2::computeEapolMic(opd2515_wpa2::kRsnAkmPsk, ptk, scratch, body + 4u, mic);
        return sameSecret(mic, eth + kMicAt, 16u);
    }

    Step onM2(uint32_t i, const uint8_t *eth, uint32_t body, uint32_t dataLen, uint64_t nowMs, Step s) {
        Client &c = clients[i];
        uint8_t ptk[48];
        opd2515_wpa2::deriveWpa2Ptk(cfg.pmk, cfg.mac, c.mac, c.anonce, eth + kNonceAt, ptk);
        if (!checkMic(eth, body, ptk)) { stats.eapolMic++; return s; }   // most likely a wrong password
        ElemWalk w(eth + kDataAt, dataLen);
        Elem e;
        bool same = false;
        while (w.next(&e)) {
            if (e.id != 48u) continue;
            same = e.len + 2u == c.caps.rsnLen && memcmp(e.body - 2, c.caps.rsn, c.caps.rsnLen) == 0;
            break;
        }
        if (!same) {   // somebody changed the association request on its way
            stats.eapolElement++;
            memset(ptk, 0, sizeof(ptk));
            return kick(i, kReasonIeDifferent);
        }
        memcpy(c.ptk, ptk, sizeof(ptk));
        memset(ptk, 0, sizeof(ptk));
        enter(c, kWaitM4, nowMs);
        return s;
    }

    uint32_t keyMessage(const Client &c) {
        KeyMessage m = { kInfoM1, 16u, c.replay, c.anonce, nullptr, 0u };
        if (c.state == kWaitM2) return buildKeyMessage(tx, sizeof(tx), c.mac, cfg.mac, m, nullptr, scratch);
        m.plain = plain;
        if (c.state == kWaitM4) {
            m.info = kInfoM3;
            uint32_t rsnLen = 0u;
            const uint8_t *rsn = ownRsn(&rsnLen);
            memcpy(plain, rsn, rsnLen);
            // During a change of the group key a newcomer gets the new one right away
            m.plainLen = rsnLen + gtkKde(plain + rsnLen, rekeying ? nextGtk : gtk, rekeying ? static_cast<uint8_t>(3u - gtkIdx) : gtkIdx);
        } else {
            m.info = kInfoG1;
            m.keyLen = 0u;
            m.nonce = nullptr;
            m.plainLen = gtkKde(plain, nextGtk, static_cast<uint8_t>(3u - gtkIdx));
        }
        const uint32_t n = buildKeyMessage(tx, sizeof(tx), c.mac, cfg.mac, m, c.ptk, scratch);
        memset(plain, 0, sizeof(plain));
        memset(scratch, 0, 96u);
        return n;
    }

    // New group key whenever somebody who knew the old one is gone
    Step rekey(uint64_t nowMs, Step s) {
        if (rekeying) {
            for (uint32_t i = 0u; i < kMaxClients; ++i) {
                if (clients[i].gtkPending) return s;
            }
            memcpy(gtk, nextGtk, sizeof(gtk));
            memset(nextGtk, 0, sizeof(nextGtk));
            gtkIdx = static_cast<uint8_t>(3u - gtkIdx);
            rekeying = false;
            stats.rekeys++;
            s.installGtk = true;
            return s;
        }
        if (!rekeyWanted || broken || nowMs < gtkMs) return s;
        for (uint32_t i = 0u; i < kMaxClients; ++i) {
            if (clients[i].state == kWaitM4) return s;   // it is just being told the current key
        }
        rekeyWanted = false;
        rekeying = true;
        random(nextGtk, sizeof(nextGtk));
        for (uint32_t i = 0u; i < kMaxClients; ++i) {
            if (clients[i].state != kUp) continue;
            clients[i].gtkPending = true;
            clients[i].tries = 0u;
            clients[i].deadlineMs = nowMs;
        }
        return tick(nowMs);
    }
};

// ---- Data frames ----

// Whose a received frame is, by the number that the hardware gave to its sender. `core`: null while the hotspot is off. A client that has left
// goes on sending for a moment, and its frames come out of the rings when nobody knows its address or even its number any more, or after the
// hotspot has ended. None of them may reach the tablet's own connection.
enum RxOwner : uint8_t { kRxNotOurs = 0, kRxClient, kRxStranger, kRxLate };
inline RxOwner rxOwner(const opd2515_dp::HttPeers &peers, uint32_t peerId, const uint8_t from[6], const Core *core) {
    const opd2515_dp::HttPeer *p = peers.find(peerId);
    const bool known = core && core->find(from) != kNobody;
    if ((p ? p->vdevId : peers.goneFrom(peerId)) != kVdevId) return !p && known ? kRxClient : kRxNotOurs;   // no map came for it: by its address
    if (!core || !p) return kRxLate;
    if (!sameMac(p->mac, from)) return kRxStranger;   // a client that uses another address
    return known ? kRxClient : kRxLate;
}

enum Way : uint8_t { kWayDrop = 0, kWayHost = 1, kWayAir = 2, kWayBoth = 3 };

// Where a frame from client `from` goes. `up[i]`: client i has its keys. `secret`: it came encrypted; anybody could send one that did not under the
// client's address.
inline Way wayFromClient(const uint8_t *eth, uint32_t len, bool secret, const uint8_t (*macs)[6], const bool *up, uint32_t from) {
    if (len < 14u || from >= kMaxClients || !up[from] || !secret) return kWayDrop;
    if (eth[0] & 1u) return kWayBoth;
    for (uint32_t i = 0u; i < kMaxClients; ++i) {
        if (up[i] && sameMac(eth, macs[i])) return i == from ? kWayDrop : kWayAir;
    }
    return kWayHost;
}

// Who may be sent to: everybody who is in, for a frame to all; otherwise the owner of the address
inline bool wayToClient(const uint8_t *eth, uint32_t len, const uint8_t (*macs)[6], const bool *up) {
    if (len < 14u) return false;
    for (uint32_t i = 0u; i < kMaxClients; ++i) {
        if (up[i] && ((eth[0] & 1u) || sameMac(eth, macs[i]))) return true;
    }
    return false;
}

// ---- Firmware commands ----

constexpr uint32_t kCmdBcnTmpl      = 0x00007003u;   // WMI_BCN_TMPL_CMDID
constexpr uint32_t kCmdPrbTmpl      = 0x00007007u;   // WMI_PRB_TMPL_CMDID
constexpr uint16_t kTlvBcnTmpl      = 0x0067u;
constexpr uint16_t kTlvPrbTmpl      = 0x0068u;
constexpr uint16_t kTlvBcnPrbInfo   = 0x0069u;
constexpr uint16_t kTlvBcnMlInfo    = 0x0436u;
constexpr uint16_t kTlvPrbMlInfo    = 0x0460u;
constexpr uint32_t kParamBeaconInterval  = 0x03u;    // WMI_VDEV_PARAM_*
constexpr uint32_t kParamSlotTime        = 0x07u;    // 1 = long, 2 = short
constexpr uint32_t kParamDtimPeriod      = 0x0du;
constexpr uint32_t kParamProtectionMode  = 0x1au;    // 0 none, 1 CTS to self
constexpr uint32_t kParamIdleMin         = 0x28u;    // seconds; then the firmware asks a silent client
constexpr uint32_t kParamIdleMax         = 0x29u;
constexpr uint32_t kParamUnresponsive    = 0x2au;    // and reports it as gone (PEER_STA_KICKOUT)

inline uint32_t putTemplate(uint8_t *out, uint32_t at, const uint8_t *frame, uint32_t len, uint32_t mlo, uint16_t mlTag) {
    wrLe32(out + at, makeTlvHdr(kTlvBcnPrbInfo, 8u));        // capabilities and ERP: 0, the frame has them
    at += 12u;
    const uint32_t padded = (len + 3u) & ~3u;
    wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvArrayByte, static_cast<uint16_t>(padded)));
    memcpy(out + at + 4u, frame, len);
    at += 4u + padded;
    if (mlo) {                                               // partner links: none
        wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvArrayStruc, 0u));
        at += 4u;
    }
    wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvArrayStruc, 24u));
    wrLe32(out + at + 4u, makeTlvHdr(mlTag, 20u));
    return at + 28u;
}

inline uint32_t buildBcnTmplCmd(uint8_t *out, uint32_t cap, uint32_t vdev, uint32_t tim, const uint8_t *frame, uint32_t len) {
    if (!len || cap < 56u + 12u + 4u + ((len + 3u) & ~3u) + 4u + 28u) return 0u;
    memset(out, 0, 56u + 12u + 4u + ((len + 3u) & ~3u) + 4u + 28u);
    wrLe32(out + 0u, makeTlvHdr(kTlvBcnTmpl, 52u));
    wrLe32(out + 4u, vdev);
    wrLe32(out + 8u, tim);
    wrLe32(out + 12u, len);
    return putTemplate(out, 56u, frame, len, 1u, kTlvBcnMlInfo);
}

inline uint32_t buildPrbTmplCmd(uint8_t *out, uint32_t cap, uint32_t vdev, const uint8_t *frame, uint32_t len) {
    if (!len || cap < 16u + 12u + 4u + ((len + 3u) & ~3u) + 28u) return 0u;
    memset(out, 0, 16u + 12u + 4u + ((len + 3u) & ~3u) + 28u);
    wrLe32(out + 0u, makeTlvHdr(kTlvPrbTmpl, 12u));
    wrLe32(out + 4u, vdev);
    wrLe32(out + 8u, len);
    return putTemplate(out, 16u, frame, len, 0u, kTlvPrbMlInfo);
}

// WMI_PEER_* flags of wmi_unified.h. (kPeerFlagLdpc and kPeerFlagDynMimops of Opd2515WifiProto.h carry other names there.)
constexpr uint32_t kPeerQos = 0x2u, kPeerNeedPtk = 0x4u, kPeerHt = 0x1000u, kPeer40 = 0x2000u, kPeerStbc = 0x8000u, kPeerLdpc = 0x10000u,
                   kPeerStaticMimoPs = 0x40000u, kPeerSpatialMux = 0x200000u, kPeerVht = 0x2000000u, kPeer80 = 0x4000000u;

// Streams beyond the second marked "not supported"
inline uint16_t twoStreams(uint16_t map) { return static_cast<uint16_t>(map | 0xfff0u); }

// WMI_PEER_ASSOC_CMDID for a client, from what it said in its association request
inline uint32_t buildClientAssocCmd(uint8_t *out, uint32_t cap, uint32_t vdev, const uint8_t mac[6], uint16_t aid,
                                    const ClientCaps &k, const ApConfig &c) {
    uint8_t ht[16];
    uint32_t nHt = 0u;
    if (k.ht) {
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (k.htMcs[i / 8u] & (1u << (i % 8u))) ht[nHt++] = static_cast<uint8_t>(i);
        }
    }
    const uint32_t legAl = (k.numRates + 3u) & ~3u, htAl = (nHt + 3u) & ~3u;
    const uint32_t total = 0x118u + 4u + legAl + 4u + htAl + 24u + 4u + 72u + 12u;
    if (cap < total) return 0u;
    memset(out, 0, total);
    const bool two = k.ht && k.htMcs[1] != 0u;
    const bool wide40 = k.ht && c.wide() && (k.htInfo & 0x0002u);
    const bool vht = k.vht && c.wide();
    uint32_t nss = two ? 2u : 1u;
    if (vht) nss = ((k.vhtRxMap >> 2) & 3u) != 3u ? 2u : 1u;
    uint32_t flags = kPeerNeedPtk;
    if (k.qos) flags |= kPeerQos;
    if (k.ht) {
        flags |= kPeerHt;
        if (wide40 || vht) flags |= kPeer40;
        if ((k.htInfo & 0x0001u) || (vht && (k.vhtInfo & 0x10u))) flags |= kPeerLdpc;
        if (k.htInfo & 0x0300u) flags |= kPeerStbc;             // it can receive space-time coding
        const uint32_t smps = (k.htInfo >> 2) & 3u;             // 0 static, 1 dynamic, 3 off
        if (smps == 0u) flags |= kPeerStaticMimoPs;
        else if (smps == 1u) flags |= 0x20000u;
        else flags |= kPeerSpatialMux;
    }
    if (vht) flags |= kPeerVht | kPeer80;
    wrLe32(out + 0x000u, makeTlvHdr(opd2515_wmi::kTlvPeerAssocFixed, 0x114u));
    wrWmiMac(out + 0x004u, mac);
    wrLe32(out + 0x00cu, vdev);
    wrLe32(out + 0x010u, 1u);
    wrLe32(out + 0x014u, aid);
    wrLe32(out + 0x018u, flags);
    wrLe32(out + 0x01cu, k.info);
    wrLe32(out + 0x020u, k.listen);
    if (k.ht) {
        static const uint8_t kDensity[8] = { 0u, 1u, 1u, 1u, 2u, 4u, 8u, 16u };   // microseconds
        const uint32_t exponent = vht ? (k.vhtInfo >> 23) & 7u : k.ampdu & 3u;
        wrLe32(out + 0x024u, k.htInfo);
        wrLe32(out + 0x028u, (1u << (13u + exponent)) - 1u);
        wrLe32(out + 0x02cu, kDensity[(k.ampdu >> 2) & 7u]);
        const bool sgi = (k.htInfo & ((wide40 || vht) ? 0x0040u : 0x0020u)) != 0u;
        wrLe32(out + 0x030u, 0x08u | (two ? 0x01u : 0u) | ((wide40 || vht) ? 0x02u : 0u) | (sgi ? 0x04u : 0u));
    }
    wrLe32(out + 0x034u, nss);
    wrLe32(out + 0x038u, vht ? k.vhtInfo : 0u);
    const bool g5 = c.is5g();
    uint32_t mode = g5 ? 0u : 1u;                               // 802.11a, 802.11g
    if (k.ht) mode = g5 ? (wide40 ? 6u : 4u) : 5u;              // HT40, HT20
    if (vht) mode = opd2515_wmi::kWmiPhyMode11acVht80;
    wrLe32(out + 0x03cu, mode);
    wrLe32(out + 0x048u, k.numRates);
    wrLe32(out + 0x04cu, nHt);
    wrLe32(out + 0x0acu, opd2515_wmi::kWmiAuthWpa2Psk);
    wrLe32(out + 0x0b4u, 0xffffffffu);
    wrLe32(out + 0x0fcu, nss);
    if (!g5) wrLe32(out + 0x104u, 0x0cu);
    uint32_t at = 0x118u;
    wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvArrayByte, static_cast<uint16_t>(legAl)));
    memcpy(out + at + 4u, k.rates, k.numRates);
    at += 4u + legAl;
    wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvArrayByte, static_cast<uint16_t>(htAl)));
    if (nHt) memcpy(out + at + 4u, ht, nHt);
    at += 4u + htAl;
    wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvVhtRateSet, 20u));
    if (vht) {   // "tx" is what we may send: the client's receive map
        const uint32_t rate = nss == 2u ? 780u : 390u;
        wrLe32(out + at + 4u, rate);
        wrLe32(out + at + 8u, twoStreams(k.vhtTxMap));
        wrLe32(out + at + 12u, rate);
        wrLe32(out + at + 16u, twoStreams(k.vhtRxMap));
    }
    at += 24u;
    wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvArrayStruc, 0u));             // no 802.11ax rates
    at += 4u;
    wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvArrayStruc, 0x44u));
    wrLe32(out + at + 4u, makeTlvHdr(opd2515_wmi::kTlvMloPeerAssocParams, 0x40u));
    at += 72u;
    for (uint32_t i = 0u; i < 3u; ++i, at += 4u) wrLe32(out + at, makeTlvHdr(opd2515_wmi::kTlvArrayStruc, 0u));
    return at;
}

// WMI_VDEV_SET_WMM_PARAMS_CMDID: what an access point itself uses (802.11-2020 table 9-155; hostapd's defaults). BE, BK, VI, VO.
inline uint32_t buildWmmCmd(uint8_t out[124], uint32_t vdev) {
    static const uint16_t k[4][4] = { { 15, 63, 3, 0 }, { 15, 1023, 7, 0 }, { 7, 15, 1, 94 }, { 3, 7, 1, 47 } };
    const uint32_t len = opd2515_wmi::buildWmiVdevSetWmmParamsCmd(out, vdev);
    for (uint32_t ac = 0u; ac < 4u; ++ac) {
        for (uint32_t i = 0u; i < 4u; ++i) wrLe32(out + 0x0cu + ac * 0x1cu + i * 4u, k[ac][i]);
    }
    return len;
}

} // namespace opd2515_ap
