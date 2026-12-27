// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors.
// Host tests of board/opd2515/package/Opd2515WifiTxPower.h: the limits for the body and those of the country.
// Expected values: the structures of fw-api wmi_unified.h, copied field by field below; the order of the elements of
// WMI_SERVICE_READY_EXT_EVENTID in wmi_tlv_defs.h; the pairs of rows of ColorOS (/odm/etc/wifi/wifisar.cfg of 16.0.8.310);
// the rules of the countries in reg_db.c of the stock kernel and in the event of this tablet's firmware.
#undef NDEBUG
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "Opd2515WifiTxPower.h"

using namespace opd2515_txpower;

namespace {

using Bytes = std::vector<uint8_t>;

// wmi_unified.h, "This command is sent from WLAN host driver to firmware to notify the updated Specific Absorption Rate (SAR) limits"
struct SarFixed { uint32_t tlv_header, sar_enable, num_limit_rows, commit_limits; };
struct SarRow   { uint32_t tlv_header, band_id, chain_id, mod_id, limit_index, validity_bitmap; };
struct SarCmd   { SarFixed fixed; uint32_t array; SarRow row[2]; };
struct GetCmd   { uint32_t tlv_header, reserved; };
struct GetFixed { uint32_t tlv_header, sar_enable, num_limit_rows; };
struct GetRow   { uint32_t tlv_header, band_id, chain_id, mod_id, limit_value; };
struct Channel  { uint32_t tlv_header, mhz, band_center_freq1, band_center_freq2, info, reg_info_1, reg_info_2; };

uint32_t head(uint32_t tag, size_t whole) { return tag << 16 | static_cast<uint32_t>(whole - 4u); }
void add(Bytes &b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
void tlv(Bytes &b, uint32_t tag, size_t body) { add(b, tag << 16 | static_cast<uint32_t>(body)); b.resize(b.size() + body); }
uint32_t size(const Bytes &b) { return static_cast<uint32_t>(b.size()); }

void commands() {
    static_assert(sizeof(SarCmd) == kSarSetLen && sizeof(GetCmd) == kSarGetLen, "length of the commands");
    // wmi_sar_feature_state_flags, counted: OFF 0, SET_0..4 1..5, NO_CHANGE 6, USER_DEFINED 7, V2_0 8
    const struct { Rows rows; uint32_t a, b; } stock[] = { { kNoBt, 1, 2 }, { kBody, 3, 4 }, { kIdle, 0, 0 } };
    for (const auto &s : stock) {
        uint8_t raw[kSarSetLen + 4u];
        memset(raw, 0xa5, sizeof(raw));
        assert(buildSarSet(raw, s.rows) == sizeof(SarCmd) && raw[kSarSetLen] == 0xa5);
        SarCmd c;
        memcpy(&c, raw, sizeof(c));
        assert(c.fixed.tlv_header == head(0x24e, sizeof(SarFixed)) && c.fixed.sar_enable == 8 && c.fixed.num_limit_rows == 2 && c.fixed.commit_limits == 1);
        assert(c.array == (0x12u << 16 | sizeof(c.row)));
        for (uint32_t i = 0; i < 2; ++i) {
            assert(c.row[i].tlv_header == head(0x24f, sizeof(SarRow)) && c.row[i].chain_id == i && c.row[i].limit_index == (i ? s.b : s.a));
            assert(c.row[i].validity_bitmap == 2 && c.row[i].band_id == 0 && c.row[i].mod_id == 0);   // WMI_SAR_CHAIN_ID_VALID_MASK
        }
        assert(buildSarSet(raw, s.rows, true) == sizeof(SarCmd));       // the same rows, the second antenna first
        memcpy(&c, raw, sizeof(c));
        assert(c.row[0].chain_id == 1 && c.row[0].limit_index == s.b && c.row[1].chain_id == 0 && c.row[1].limit_index == s.a);
    }
    uint8_t raw[kSarGetLen];
    assert(buildSarGet(raw) == sizeof(GetCmd));
    GetCmd g;
    memcpy(&g, raw, sizeof(g));
    assert(g.tlv_header == head(0x2c4, sizeof(g)) && g.reserved == 0);
}

// Without an order it is the pair ColorOS uses while Bluetooth sends, the lowest one with a band in use
void byItself() {
    const State s;
    assert(s.rows.antenna[0] == 3 && s.rows.antenna[1] == 4 && s.result == kNoAnswer && s.sent == 0);
}

void answers() {
    Bytes b;
    add(b, 0x2bbu << 16 | 4u); add(b, 0);
    assert(sarResult(b.data(), size(b)) == 0);
    b[4] = 2;
    assert(sarResult(b.data(), size(b)) == 2 && sarResult(b.data(), 7) == kNoAnswer && sarResult(b.data(), 0) == kNoAnswer);
    b[2] = 0;
    assert(sarResult(b.data(), size(b)) == kNoAnswer);

    struct { GetFixed f; uint32_t array; GetRow row[2]; } e = {
        { head(0x2c5, sizeof(GetFixed)), 8, 2 }, 0x12u << 16 | sizeof(GetRow) * 2,
        { { head(0x2c6, sizeof(GetRow)), 0, 0, 0, 3 }, { head(0x2c6, sizeof(GetRow)), 0, 1, 0, 4 } } };
    Bytes n(sizeof(e));
    memcpy(n.data(), &e, sizeof(e));
    SarNow s = sarNow(n.data(), size(n));
    assert(s.valid && s.mode == 8 && s.count == 2 && s.entry[0].antenna == 0 && s.entry[0].row == 3 && s.entry[1].antenna == 1 && s.entry[1].row == 4);
    s = sarNow(n.data(), size(n) - 1u);                                    // the second row is cut off
    assert(s.valid && s.count == 1 && s.entry[0].row == 3 && s.entry[1].antenna == kNoAnswer && s.entry[1].row == kNoAnswer);
    s = sarNow(n.data(), sizeof(GetFixed));
    assert(s.valid && s.count == 0 && s.entry[0].row == kNoAnswer);
    e.row[1].chain_id = 0; e.row[1].limit_value = 0;                       // what the tablet's firmware answers: the first entry stays readable
    memcpy(n.data(), &e, sizeof(e));
    s = sarNow(n.data(), size(n));
    assert(s.valid && s.count == 2 && s.entry[0].antenna == 0 && s.entry[0].row == 3 && s.entry[1].antenna == 0 && s.entry[1].row == 0);
    assert(!sarNow(n.data(), 11).valid && !sarNow(b.data(), size(b)).valid);
    e.f.tlv_header = 0x2c5u << 16 | 0xfffcu;                               // a length that lies
    memcpy(n.data(), &e, sizeof(e));
    s = sarNow(n.data(), size(n));
    assert(s.valid && s.count == 0);
}

// WMITLV_TABLE_WMI_SERVICE_READY_EXT_EVENTID: ten elements up to sar_caps, then three more
Bytes serviceReadyExt(uint32_t version) {
    Bytes b;
    tlv(b, 0x1ac, 80);                                             // fixed part, as this tablet's firmware sends it
    tlv(b, 0x1ad, 8);
    tlv(b, 0x12, 16); tlv(b, 0x12, 240);                           // hw_mode_caps, mac_phy_caps
    tlv(b, 0x1b0, 4);
    tlv(b, 0x12, 44); tlv(b, 0x12, 0); tlv(b, 0x12, 0); tlv(b, 0x12, 0);
    add(b, 0x2bcu << 16 | 4u); add(b, version);
    tlv(b, 0x12, 0); tlv(b, 0x12, 0); tlv(b, 0x12, 0);
    return b;
}

void whichTable() {
    Bytes b = serviceReadyExt(2);                                  // WMI_SAR_VERSION_2_DBS_SAR
    assert(tableKind(b.data(), size(b)) == kTableDbs);
    b = serviceReadyExt(4);                                        // the general board file of the modem partition
    assert(tableKind(b.data(), size(b)) == 4);
    b = serviceReadyExt(2);
    for (uint32_t cut = 0; cut <= size(b); ++cut) {
        const Bytes part(b.begin(), b.begin() + cut);
        assert(tableKind(part.data(), cut) == (cut >= size(b) - 12u ? kTableDbs : kTableUnknown));
    }
    assert(State().table == kTableUnknown);                        // nothing heard, nothing sent
}

struct R { uint16_t from, to; uint8_t dbm, gain; };
Bytes rulesEvent(const std::vector<R> &rules, bool ext = false) {  // wmi_regulatory_rule_struct, with one word more in the longer event
    Bytes b;
    tlv(b, 0x261, 0x3c);
    const uint32_t body = ext ? 16u : 12u;
    add(b, 0x12u << 16 | static_cast<uint32_t>(rules.size()) * (body + 4u));
    for (const R &r : rules) {
        add(b, (ext ? 0x3a9u : 0x260u) << 16 | body);
        add(b, r.from | static_cast<uint32_t>(r.to) << 16);
        add(b, 80u | static_cast<uint32_t>(r.dbm) << 16 | static_cast<uint32_t>(r.gain) << 24);
        add(b, 0);
        if (ext) add(b, 0);
    }
    return b;
}
const std::vector<R> kUs = { { 2402, 2472, 36, 6 }, { 5170, 5250, 23, 0 }, { 5250, 5330, 22, 0 }, { 5490, 5710, 27, 0 }, { 5735, 5835, 30, 0 } };   // this tablet
const std::vector<R> kCn = { { 2402, 2482, 20, 0 }, { 5170, 5250, 23, 0 }, { 5250, 5330, 23, 0 }, { 5735, 5835, 33, 0 } };                           // CHNA, APL14
const std::vector<R> kEu = { { 2402, 2482, 20, 0 }, { 5170, 5250, 23, 0 }, { 5250, 5330, 23, 0 }, { 5490, 5710, 30, 0 }, { 5735, 5875, 14, 0 } };    // WORLD, ETSI13

void rules() {
    Rules r;
    assert(r.most(5745, 20) == 20);                                // nothing heard yet
    Bytes b = rulesEvent(kUs);
    assert(r.take(b.data(), size(b), 5) && !r.take(b.data(), size(b), 5));     // the same rules again are nothing new
    assert(r.count == 5 && r.most(2412, 99) == 36 && r.most(2462, 99) == 36 && r.most(2467, 99) == 99 && r.most(5180, 99) == 23 && r.most(5240, 99) == 23);
    assert(r.most(5260, 99) == 22 && r.most(5500, 99) == 27 && r.most(5825, 99) == 30 && r.most(5845, 99) == 99);
    for (uint32_t mhz : { 2412u, 2462u, 5180u, 5320u, 5500u, 5745u, 5825u }) assert(r.most(mhz, 20) == 20);   // never raised
    b = rulesEvent(kCn);
    assert(r.take(b.data(), size(b), 4));
    assert(r.count == 4 && r.most(2412, 20) == 20 && r.most(5745, 20) == 20 && r.most(5500, 99) == 99);
    for (bool ext : { false, true }) {
        b = rulesEvent(kEu, ext);
        assert(r.take(b.data(), size(b), 5) == !ext);
        assert(r.count == 5 && r.most(5745, 20) == 14 && r.most(5700, 20) == 20 && r.most(5260, 20) == 20);
        const Bytes us = rulesEvent(kUs);
        for (uint32_t cut = 0; cut < size(b); ++cut) {             // cut off: the rules from before stay, all of them
            const Bytes part(b.begin(), b.begin() + cut);
            Rules p;
            assert(p.take(us.data(), size(us), 5) && !p.take(part.data(), cut, 5) && p.count == 5 && p.cut == 1 && p.most(5745, 99) == 30);
        }
    }
    b = rulesEvent({ { 5170, 5250, 23, 0 }, { 5945, 6425, 14, 0 }, { 5735, 5835, 0, 0 } }, true);    // 6 GHz, and a rule without a power
    assert(r.take(b.data(), size(b), 2) && r.count == 1);
    assert(!r.take(b.data(), size(b), 3) && !r.take(b.data(), size(b), 0) && r.count == 1 && r.cut == 2);
    b = rulesEvent(std::vector<R>(Rules::kMost + 3u, R{ 5170, 5250, 17, 0 }));
    assert(r.take(b.data(), size(b), Rules::kMost + 3u));
    assert(r.count == Rules::kMost && r.lost == 3 && r.most(5200, 20) == 17);
}

Channel channelAt(const uint8_t *cmd, uint32_t off) { Channel c; memcpy(&c, cmd + off, sizeof(c)); return c; }
void power(const Channel &c, uint32_t mhz, uint32_t dbm) {
    // reg_info_1: min, max, regulatory power, class; reg_info_2: antenna gain, max tx power, width
    assert(c.tlv_header == head(0x50, sizeof(Channel)) && c.mhz == mhz);
    assert((c.reg_info_1 >> 8 & 0xffu) == dbm && (c.reg_info_1 >> 16 & 0xffu) == dbm && (c.reg_info_2 >> 8 & 0xffu) == dbm);
}

void channelsInCommands() {
    using namespace opd2515_wmi;
    assert(hasChannels(0x3003) && hasChannels(0x5003) && hasChannels(0x5004) && !hasChannels(0x5001) && !hasChannels(0x7009));
    const uint32_t mhz[] = { 2412, 5180, 5700, 5745, 5825 };
    const uint32_t eu[]  = { 20, 20, 20, 14, 14 };
    uint8_t list[0x14 + 28 * 5], before[sizeof(list)];
    assert(buildWmiScanChanListCmd(before, sizeof(before), mhz, 5) == sizeof(before));

    Rules r;
    for (const auto &same : { std::vector<R>(), kUs, kCn }) {      // at home the commands are byte for byte what they were
        const Bytes b = rulesEvent(same);
        assert(r.take(b.data(), size(b), size(same)) == !same.empty());
        memcpy(list, before, sizeof(list));
        r.lower(list, sizeof(list));
        assert(memcmp(list, before, sizeof(list)) == 0 && r.lowered == 0);
    }
    const Bytes b = rulesEvent(kEu);
    assert(r.take(b.data(), size(b), 5));
    r.lower(list, sizeof(list));
    assert(r.lowered == 2);
    for (uint32_t i = 0; i < 5; ++i) {
        Channel c = channelAt(list, 0x14 + 28 * i), was = channelAt(before, 0x14 + 28 * i);
        power(c, mhz[i], eu[i]);
        assert(c.info == was.info && (c.reg_info_1 & 0xff0000ffu) == (was.reg_info_1 & 0xff0000ffu) && (c.reg_info_2 & 0xffff00ffu) == (was.reg_info_2 & 0xffff00ffu));
    }
    uint8_t start[0xc0], restart[0xac];
    assert(buildWmiVdevStartCmd(start, 1, 5745, 4, nullptr, 0) == sizeof(start) && buildWmiVdevRestartCmd(restart, 1, 5745, 4) == sizeof(restart));
    power(channelAt(start, 0x8c), 5745, 20);
    r.lower(start, sizeof(start));
    r.lower(restart, sizeof(restart));
    power(channelAt(start, 0x8c), 5745, 14);
    power(channelAt(restart, 0x8c), 5745, 14);
    r.lower(start, sizeof(start));                                 // twice changes nothing
    power(channelAt(start, 0x8c), 5745, 14);
    assert(r.lowered == 4);
    for (uint32_t cut = 0; cut < sizeof(list); ++cut) { Bytes part(before, before + cut); r.lower(part.data(), cut); }   // ASan watches the ends
}

}  // namespace

int main() {
    commands();
    byItself();
    answers();
    whichTable();
    rules();
    channelsInCommands();
    std::puts("wifi_txpower_host_test: PASS");
}
