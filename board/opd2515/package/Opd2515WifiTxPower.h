// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors.
// Opd2515WifiTxPower.h - how loud the Wi-Fi radio may be: the limit next to a body (SAR) and the limit of the country.
//
// Body: the board file has a table of limits, but the firmware of this chip uses it only after the host has named a row for each antenna.
// Until then the row is -2, "none" (phyrf_bdf.c, phyrf_bdf_ParseResidentSARTable). ColorOS names them at every start of the Wi-Fi and
// whenever the situation changes: /odm/bin/wifisar with the pairs of /odm/etc/wifi/wifisar.cfg. The limits stay in the board file, here are
// only the numbers of the rows.
// Country: the firmware sends the rules of the country it is set to. The stock driver puts the power of the rule into every channel
// (wma_scan_roam.c, wmi_unified_tlv.c); here it lowers the fixed value where a rule asks for less, and never raises it.
//
// Layouts and numbers: fw-api, wmi_unified.h and wmi_tlv_defs.h.
// No kernel dependencies: the driver and tests/wifi_txpower_host_test.cpp compile this file.
#pragma once
#include <stdint.h>
#include "Opd2515WifiProto.h"

namespace opd2515_txpower {

constexpr uint32_t kCmdSarSet    = 0x29006u;   // WMI_SAR_LIMITS_CMDID
constexpr uint32_t kCmdSarGet    = 0x29007u;   // WMI_SAR_GET_LIMITS_CMDID
constexpr uint32_t kEvtSarNow    = 0x29002u;   // WMI_SAR_GET_LIMITS_EVENTID
constexpr uint32_t kEvtSarResult = 0x1d01cu;   // WMI_SAR2_RESULT_EVENTID

constexpr uint16_t kTlvSarSet = 0x24eu, kTlvSarRow = 0x24fu, kTlvSarResult = 0x2bbu, kTlvSarCaps = 0x2bcu;
constexpr uint16_t kTlvSarGet = 0x2c4u, kTlvSarNow = 0x2c5u, kTlvSarNowRow = 0x2c6u;
constexpr uint16_t kTlvRule = 0x260u, kTlvRuleExt = 0x3a9u;

constexpr uint32_t kSarOnRows    = 8u;     // WMI_SAR_FEATURE_ON_SAR_V2_0: a row of the table for each antenna
constexpr uint32_t kTableDbs     = 2u;     // WMI_SAR_VERSION_2_DBS_SAR: the table of this tablet's board file
constexpr uint32_t kTableUnknown = 0x80u;  // WMI_SAR_VERSION_INVALID
constexpr uint32_t kNoAnswer     = 0xffffffffu;

struct Rows { uint8_t antenna[2]; };
constexpr Rows kBody = {{3u, 4u}};    // Bluetooth sends too, whatever the band. Always ordered: this driver does not know what Bluetooth does
constexpr Rows kNoBt = {{1u, 2u}};    // Bluetooth is silent
constexpr Rows kIdle = {{0u, 0u}};    // no network on either band
// Not used here: 1/1 and 1/5, which ColorOS orders for two signals of the modem side ("dcsar0", "dcsar1").

// The kind of table in the board file, from WMI_SERVICE_READY_EXT_EVENTID
inline uint32_t tableKind(const uint8_t *tlvs, uint32_t len) {
    for (uint32_t off = 0u; off + 4u <= len; ) {
        const uint32_t h = opd2515_wmi::rdLe32(tlvs + off), n = h & 0xffffu;
        if (n > len - off - 4u) break;
        if ((h >> 16) == kTlvSarCaps && n >= 4u) return opd2515_wmi::rdLe32(tlvs + off + 4u);
        off += 4u + ((n + 3u) & ~3u);
    }
    return kTableUnknown;
}

constexpr uint32_t kSarSetLen = 0x44u, kSarGetLen = 8u;

// lastFirst: the second antenna first, to see how the firmware answers (`s6 wifi sar turned`)
inline uint32_t buildSarSet(uint8_t out[kSarSetLen], const Rows &r, bool lastFirst = false) {
    using namespace opd2515_wmi;
    wrLe32(out + 0x00u, makeTlvHdr(kTlvSarSet, 0x0cu));
    wrLe32(out + 0x04u, kSarOnRows);
    wrLe32(out + 0x08u, 2u);                  // rows that follow
    wrLe32(out + 0x0cu, 1u);                  // commit: apply now
    wrLe32(out + 0x10u, makeTlvHdr(kTlvArrayStruc, 0x30u));
    for (uint32_t i = 0u; i < 2u; ++i) {
        const uint32_t a = lastFirst ? 1u - i : i;
        uint8_t *row = out + 0x14u + i * 0x18u;
        wrLe32(row + 0x00u, makeTlvHdr(kTlvSarRow, 0x14u));
        wrLe32(row + 0x04u, 0u);              // band: any
        wrLe32(row + 0x08u, a);
        wrLe32(row + 0x0cu, 0u);              // modulation: any
        wrLe32(row + 0x10u, r.antenna[a]);
        wrLe32(row + 0x14u, 2u);              // only the antenna is told
    }
    return kSarSetLen;
}

inline uint32_t buildSarGet(uint8_t out[kSarGetLen]) {
    opd2515_wmi::wrLe32(out, opd2515_wmi::makeTlvHdr(kTlvSarGet, 4u));
    opd2515_wmi::wrLe32(out + 4u, 0u);
    return kSarGetLen;
}

// 0 = taken, 1 = no such antenna, 2 = no such row, 4 = wrong command, 8 = no table
inline uint32_t sarResult(const uint8_t *tlvs, uint32_t len) {
    return len >= 8u && opd2515_wmi::rdLe32(tlvs) >> 16 == kTlvSarResult ? opd2515_wmi::rdLe32(tlvs + 4u) : kNoAnswer;
}

struct SarNow {
    bool     valid = false;
    uint32_t mode = 0u;                             // WMI_SAR_FEATURE_*
    uint32_t count = 0u;                            // entries of the answer, as they came: this firmware's second one is always 0/0
    struct { uint32_t antenna, row; } entry[2] = { { kNoAnswer, kNoAnswer }, { kNoAnswer, kNoAnswer } };
};

inline SarNow sarNow(const uint8_t *tlvs, uint32_t len) {
    using opd2515_wmi::rdLe32;
    SarNow s;
    if (len < 12u || rdLe32(tlvs) >> 16 != kTlvSarNow || (rdLe32(tlvs) & 0xffffu) < 8u) return s;
    s.valid = true;
    s.mode = rdLe32(tlvs + 4u);
    uint32_t off = 4u + (rdLe32(tlvs) & 0xffffu);
    if (off + 4u > len || rdLe32(tlvs + off) >> 16 != opd2515_wmi::kTlvArrayStruc) return s;
    for (off += 4u; off + 20u <= len && rdLe32(tlvs + off) >> 16 == kTlvSarNowRow; off += 20u) {
        if (s.count < 2u) s.entry[s.count] = { rdLe32(tlvs + off + 8u), rdLe32(tlvs + off + 16u) };
        ++s.count;
    }
    return s;
}

// ---- The rules of the country ----
struct Rules {
    struct Rule { uint16_t from, to; uint8_t dbm; };
    static constexpr uint32_t kMost = 16u;
    Rule     rule[kMost] = {};
    uint32_t count = 0u;
    uint32_t lost = 0u;       // more rules than room
    uint32_t cut = 0u;        // events with fewer or more rules than they say: not used
    uint32_t lowered = 0u;    // channels sent with less than the driver's own value

    // WMI_REG_CHAN_LIST_CC(_EXT)_EVENTID. The 6 GHz rules of the longer event are left out, this chip has no such band. `want` = how many rules for
    // 2.4 and 5 GHz the event says it has. One that was cut off changes nothing: a channel without its rule would get more power. True = other rules now.
    bool take(const uint8_t *tlvs, uint32_t len, uint32_t want) {
        using opd2515_wmi::rdLe32;
        Rule     got[kMost] = {};
        uint32_t n0 = 0u, seen = 0u, more = 0u;
        for (uint32_t off = 0u; off + 4u <= len; ) {
            const uint32_t h = rdLe32(tlvs + off), tag = h >> 16, n = h & 0xffffu;
            if (tag == opd2515_wmi::kTlvArrayStruc) { off += 4u; continue; }    // its elements have headers of their own
            if (n > len - off - 4u) break;
            if ((tag == kTlvRule || tag == kTlvRuleExt) && n >= 12u) {
                const uint32_t freq = rdLe32(tlvs + off + 4u);
                const Rule r = { static_cast<uint16_t>(freq), static_cast<uint16_t>(freq >> 16), tlvs[off + 10u] };
                if (r.from < 5925u) {
                    ++seen;
                    if (r.dbm != 0u && n0 < kMost) got[n0++] = r;
                    else if (r.dbm != 0u) ++more;
                }
            }
            off += 4u + ((n + 3u) & ~3u);
        }
        if (want == 0u || seen != want) { ++cut; return false; }
        lost += more;
        bool same = n0 == count;
        for (uint32_t i = 0u; same && i < n0; ++i) same = got[i].from == rule[i].from && got[i].to == rule[i].to && got[i].dbm == rule[i].dbm;
        for (uint32_t i = 0u; i < n0; ++i) rule[i] = got[i];
        count = n0;
        return !same;
    }

    // What a channel may have at most; `own` when no rule covers its 20 MHz
    uint32_t most(uint32_t mhz, uint32_t own) const {
        for (uint32_t i = 0u; i < count; ++i)
            if (rule[i].from + 10u <= mhz && mhz + 10u <= rule[i].to && rule[i].dbm < own) own = rule[i].dbm;
        return own;
    }

    // Every wmi_channel in a finished command (list of channels, start and restart of an interface)
    void lower(uint8_t *tlvs, uint32_t len) {
        using namespace opd2515_wmi;
        for (uint32_t off = 0u; off + 4u <= len; ) {
            const uint32_t h = rdLe32(tlvs + off), tag = h >> 16, n = h & 0xffffu;
            if (tag == kTlvArrayStruc) { off += 4u; continue; }
            if (n > len - off - 4u) break;
            if (tag == kTlvWmiChannel && n >= 0x18u) {
                uint8_t *ch = tlvs + off;
                const uint32_t own = ch[0x15u], dbm = most(rdLe32(ch + 4u), own);
                if (dbm < own) {
                    ch[0x15u] = ch[0x16u] = ch[0x19u] = static_cast<uint8_t>(dbm);   // max_pwr, max_reg_pwr, max_tx_pwr
                    ++lowered;
                }
            }
            off += 4u + ((n + 3u) & ~3u);
        }
    }
};

inline bool hasChannels(uint32_t cmd) {
    return cmd == opd2515_wmi::kWmiCmdScanChanList || cmd == opd2515_wmi::kWmiCmdVdevStart || cmd == opd2515_wmi::kWmiCmdVdevRestart;
}

struct State {
    Rules    rules;
    Rows     rows = kBody;
    uint32_t table = kTableUnknown;
    uint32_t sent = 0u, notSent = 0u, noTable = 0u;     // orders to the firmware; failed; not given, the board file has another table
    uint32_t result = kNoAnswer, taken = 0u, refused = 0u;
    SarNow   now;
    volatile uint32_t nowSeq = 0u;
    uint32_t raw[16] = {}, rawLen = 0u;    // that answer as it came
};

}  // namespace opd2515_txpower
