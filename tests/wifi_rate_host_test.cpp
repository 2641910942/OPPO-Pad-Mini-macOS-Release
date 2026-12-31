// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors.
// Host test of board/opd2515/package/Opd2515WifiRate.h: the numbers for macOS's Wi-Fi details.
// Expected values: rates from the MCS tables of IEEE 802.11-2020 (HT, VHT) and 802.11ax-2021 (HE); the codes of 802.11a and b from the stock driver's
// table (dp_ratetable.c); the events as wmi_unified.h of the stock driver has them, copied field by field below; two words and one event of this tablet.
#undef NDEBUG
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../board/opd2515/package/Opd2515WifiRate.h"
#include "../board/opd2515/package/Opd2515Wpa2.h"

using namespace opd2515_rate;

namespace {

using Bytes = std::vector<uint8_t>;
template <typename T> Bytes bytes(const T &t) { Bytes b(sizeof(T)); memcpy(b.data(), &t, sizeof(T)); return b; }
uint32_t size(const Bytes &b) { return static_cast<uint32_t>(b.size()); }

enum { kB20, kB40, kB80, kB160, kB320 };
enum { kG08, kG04, kG16, kG32 };
// tx_rate_stats_info.h: valid, width, kind, STBC, LDPC, guard interval, MCS, OFDMA, tones, streams
uint32_t word(uint32_t type, uint32_t bw, uint32_t gi, uint32_t mcs, uint32_t nss, uint32_t ru = 0u) {
    return 1u | bw << 1 | type << 4 | 1u << 9 | gi << 10 | mcs << 12 | (ru != 0u ? 1u << 16 : 0u) | ru << 17 | (nss - 1u) << 29;
}

void rates() {
    const struct { uint32_t w; Kind kind; uint32_t mcs, nss, mhz, gi, k100; } table[] = {
        { word(2, kB40, kG04, 7, 2), kHt, 15, 2, 40, 400, 3000 },
        { word(8, kB20, kG08, 7, 1), kHt, 7, 1, 20, 800, 650 },            // 802.11n without the old preamble
        { word(3, kB20, kG08, 8, 1), kVht, 8, 1, 20, 800, 780 },
        { word(3, kB40, kG08, 9, 1), kVht, 9, 1, 40, 800, 1800 },
        { word(3, kB80, kG04, 9, 2), kVht, 9, 2, 80, 400, 8667 },
        { word(3, kB160, kG08, 9, 1), kVht, 9, 1, 160, 800, 7800 },
        { word(3, kB160, kG04, 9, 2), kVht, 9, 2, 160, 400, 17333 },
        { word(4, kB20, kG08, 11, 2), kHe, 11, 2, 20, 800, 2868 },
        { word(4, kB40, kG08, 11, 2), kHe, 11, 2, 40, 800, 5735 },
        { word(4, kB80, kG08, 11, 2), kHe, 11, 2, 80, 800, 12010 },
        { word(4, kB160, kG08, 11, 2), kHe, 11, 2, 160, 800, 24020 },
        { word(4, kB80, kG32, 7, 1), kHe, 7, 1, 80, 3200, 3063 },
        { word(4, kB80, kG16, 4, 2), kHe, 4, 2, 80, 1600, 4083 },
        { 0x27c8a245u, kHe, 10, 2, 80, 800, 10809 },                       // both from this tablet, 80 MHz
        { 0x27c89245u, kHe, 9, 2, 80, 800, 9608 },
    };
    for (const auto &x : table) {
        Rate r;
        assert(decode(x.w, &r));
        assert(r.kind == x.kind && r.mcs == x.mcs && r.nss == x.nss && r.mhz == x.mhz && r.giNs == x.gi && r.k100 == x.k100 && r.modern());
    }
    // Every code of 802.11a/g and b (dp_ratetable.c) and every MCS of one width: one stream, 800 ns
    const struct { uint32_t type, bw; Kind kind; std::vector<uint32_t> k100; } all[] = {
        { 0, kB20, kOfdm, { 480, 240, 120, 60, 540, 360, 180, 90 } },
        { 1, kB20, kCck, { 110, 55, 20, 10, 110, 55, 20 } },
        { 2, kB20, kHt, { 65, 130, 195, 260, 390, 520, 585, 650 } },
        { 3, kB80, kVht, { 293, 585, 878, 1170, 1755, 2340, 2633, 2925, 3510, 3900 } },
        { 4, kB80, kHe, { 360, 721, 1081, 1441, 2162, 2882, 3243, 3603, 4324, 4804, 5404, 6005 } },
    };
    for (const auto &x : all) {
        for (uint32_t i = 0u; i < x.k100.size(); ++i) {
            Rate r;
            assert(decode(word(x.type, x.bw, kG08, i, 1), &r) && r.kind == x.kind && r.k100 == x.k100[i]);
            assert(r.modern() == (x.kind >= kHt) && r.mcs == (r.modern() ? i : 0u) && r.nss == 1u && r.giNs == (x.kind == kCck ? 0u : 800u));
        }
    }
    // MCS 11, one stream, on each part of a channel that 802.11ax can give to one frame
    const struct { uint32_t tones, k100; } parts[] = { { 26, 147 }, { 52, 294 }, { 106, 625 }, { 242, 1434 }, { 484, 2868 }, { 996, 6005 }, { 1992, 12010 } };
    for (const auto &x : parts) {
        Rate r;
        assert(decode(word(4, kB160, kG08, 11, 1, x.tones), &r) && r.k100 == x.k100 && r.mhz == 160u);
    }
    const uint32_t bad[] = {
        0u, word(4, kB80, kG08, 5, 2) & ~1u,                               // not filled in
        word(4, kB320, kG08, 5, 2), word(4, 5, kG08, 5, 2), word(4, 7, kG08, 5, 2),
        word(5, kB20, kG08, 0, 1), word(6, kB80, kG08, 5, 2), word(7, kB20, kG08, 0, 1), word(15, kB20, kG08, 0, 1),
        word(0, kB20, kG08, 8, 1), word(1, kB20, kG08, 7, 1), word(2, kB20, kG08, 8, 1), word(3, kB80, kG08, 12, 1), word(4, kB80, kG08, 12, 1),
        word(4, kB80, kG04, 5, 1), word(3, kB80, kG16, 5, 1), word(4, kB80, kG08, 5, 5), word(4, kB80, kG08, 11, 1, 100),
    };
    for (uint32_t w : bad) {
        Rate r;
        assert(!decode(w, &r) && r.kind == kNone && r.k100 == 0u);
    }
}

// wbm2sw_completion_ring_tx.h, eight words: the source in the lowest bits of word 2, tx_rate_stats in word 5. The other words hold rates that are not meant.
struct Desc { uint32_t w[8]; };
Desc desc(uint32_t source, uint32_t rate) {
    Desc d;
    for (uint32_t i = 0u; i < 8u; ++i) d.w[i] = word(4, kB80, kG08, i, 1);
    d.w[2] = 0x4000u | source;
    d.w[5] = rate;
    return d;
}

void lastFrame() {
    const uint32_t fast = word(4, kB160, kG08, 9, 2), low = word(0, kB20, kG08, 1, 1);
    Last l;
    const auto take = [&l](uint32_t source, uint32_t rate, bool ours = true) { l.take(desc(source, rate).w, ours); };
    l.start(false);
    take(0u, low);                                 // the keys of the join: no rate of the connection
    assert(l.word == 0u && l.slow == 1u);
    take(0u, fast, false);                         // AirDrop and the like
    assert(l.word == 0u && l.good == 0u);
    take(0u, fast);
    take(0u, fast);
    assert(l.word == fast && l.good == 2u);
    take(0u, low);
    take(3u, word(4, kB20, kG08, 0, 1));           // given back by the firmware: the word means something else there
    take(0u, fast & ~1u);
    take(0u, 0u);
    take(0u, word(7, kB20, kG08, 0, 1));
    assert(l.word == fast && l.good == 2u && l.slow == 2u && l.other == 1u && l.empty == 2u && l.odd == 1u);
}

// wmi_unified.h: wmi_mgmt_rx_hdr up to pdev_id
struct MgmtHead {
    uint32_t tlv_header, channel, snr, rate, phy_mode, buf_len, status, rssi_ctl[4], flags;
    int32_t  rssi;
    uint32_t tsf_delta, rx_tsf_l32, rx_tsf_u32, pdev_id;
};

const uint8_t kAp[6] = { 2, 1, 2, 3, 4, 5 };

struct Frame { uint8_t control[4], to[6], from[6], bssid[6], sequence[2]; };
Bytes frameOf(const uint8_t *bssid) {
    Frame f = {};
    f.control[0] = 0x80u;                                                  // a beacon
    memcpy(f.from, bssid, 6u);
    memcpy(f.bssid, bssid, 6u);
    return bytes(f);
}

void feed(Noise &n, uint32_t snr, int32_t rssi, bool onChannel = true, const uint8_t *bssid = kAp) {
    MgmtHead h = {};
    h.snr = snr;
    h.rssi = rssi;
    const Bytes b = bytes(h), f = frameOf(bssid);
    n.take(b.data(), size(b) - 4u, f.data(), size(f), kAp, onChannel);
}

void noise() {
    Noise n;
    feed(n, 40u, -56);
    assert(n.dbm == -96 && n.snr == 40 && n.rssi == -56 && n.low == -96 && n.high == -96 && n.good == 1u);
    feed(n, 12u, -80);
    assert(n.dbm == -92 && n.low == -96 && n.high == -92);
    feed(n, 3u, -98);
    assert(n.dbm == -101 && n.low == -101 && n.high == -92 && n.good == 3u && n.all == 3u);
    // Of another access point; of ours, but heard while the radio was on the channel beside: they only count for the range
    const uint8_t neighbour[6] = { 2, 1, 2, 3, 4, 6 };
    feed(n, 40u, -50, true, neighbour);
    assert(n.high == -90);
    feed(n, 42u, -50, false);
    assert(n.dbm == -101 && n.good == 3u && n.all == 5u && n.odd == 0u && n.elsewhere == 1u);
    // Not filled in, or no noise that a receiver can have: the value before stays
    const struct { uint32_t snr; int32_t rssi; } strange[] = { { 0, 0 }, { 75, 0 }, { 75, 75 }, { 0, -20 }, { 75, -90 }, { 0xffffff80u, -96 }, { 12, INT32_MIN } };
    for (const auto &x : strange) feed(n, x.snr, x.rssi);
    assert(n.dbm == -101 && n.snr == 3 && n.good == 3u && n.odd == 7u && n.low == -101 && n.high == -90);
    MgmtHead h = {};
    h.snr = 40u;
    h.rssi = -56;
    const Bytes b = bytes(h), f = frameOf(kAp);
    const uint32_t need = offsetof(MgmtHead, rssi) + 4u - 4u;              // the length does not count the four bytes before it
    n.take(b.data(), need - 1u, f.data(), size(f), kAp, true);
    n.take(b.data(), need, f.data(), 23u, kAp, true);                      // cut before the end of the address
    assert(n.dbm == -101 && n.odd == 9u);
    n.take(b.data(), need, f.data(), size(f), kAp, true);
    assert(n.dbm == -96);
    n.start();
    assert(n.dbm == 0 && n.good == 0u && n.low == -101);              // a join does not end the range
}

// wmi_unified.h: wmi_stats_event_fixed_param up to num_mib_extd_stats, and wmi_pdev_stats
struct StatsHead {
    uint32_t tlv_header, stats_id, num_pdev_stats, num_vdev_stats, num_peer_stats, num_bcnflt_stats, num_chan_stats, num_mib_stats, pdev_id;
    uint32_t num_bcn_stats, num_peer_extd_stats, num_peer_extd2_stats, last_event, num_mib_extd_stats, vdev_id_info, vdev_id_info_v2;
};
struct PdevStats {
    int32_t  chan_nf;
    uint32_t tx_frame_count, rx_frame_count, rx_clear_count, cycle_count, phy_err_count, chan_tx_pwr, rest[53];
};
struct StatsEvent { StatsHead head; uint32_t array; PdevStats pdev; };

Bytes stats(uint32_t radios, uint32_t halfDbm) {
    StatsEvent e = {};
    e.head.tlv_header = 0x46u << 16 | (sizeof(StatsHead) - 4u);
    e.head.stats_id = 4u;
    e.head.num_pdev_stats = radios;
    e.array = 0x11u << 16 | sizeof(PdevStats);
    e.pdev.tx_frame_count = e.pdev.phy_err_count = 7u;
    e.pdev.chan_tx_pwr = halfDbm;
    return bytes(e);
}

void power() {
    static_assert(sizeof(StatsHead) == 64u && sizeof(PdevStats) == 240u, "sizes seen on the tablet");
    Power p;
    bool may = true, works = true;
    uint32_t out = 0u;
    const auto tick = [&](uint64_t now) { p.tick(now, [&] { return may; }, [&] { out += works ? 1u : 0u; return works; }); };
    const Bytes ok = stats(1u, 40u);
    const auto take = [&p](const Bytes &b, uint64_t now) { return p.take(b.data(), size(b), now); };
    assert(!take(ok, 1000u) && p.value(1000u) == 0u);                      // nobody has asked: that one goes to the log
    tick(1000u);
    assert(out == 0u && p.want(1000u) && !p.idle());
    assert(p.want(1001u));                                                 // a second program waits for the same answer
    assert(!take(ok, 1001u));                                              // not sent yet
    tick(1002u);
    tick(1003u);
    assert(out == 1u && p.asked == 1u && !p.idle());

    // What the firmware sends by itself when a connection ends: every count 0, eleven empty lists
    Bytes empty;
    const auto add = [&empty](uint32_t v) { for (int i = 0; i < 4; ++i) empty.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    add(0x46u << 16 | 60u);
    empty.resize(64u);
    add(0x11u << 16);
    add(0x220u << 16 | 4u);
    add(0u);
    for (int i = 0; i < 8; ++i) add(0x12u << 16);
    assert(empty.size() == 108u && !take(empty, 1003u) && !p.idle());
    for (uint32_t cut = 0u; cut < offsetof(StatsEvent, pdev.rest); ++cut) {
        const Bytes part(ok.begin(), ok.begin() + cut);                    // its own memory: the sanitizer sees a read behind it
        assert(!take(part, 1003u));
    }
    Bytes other = stats(0u, 40u);                                          // entries, but none of the radio
    assert(!take(other, 1003u));
    other = ok;
    other[offsetof(StatsEvent, array) + 2u] = 0x12u;                       // another kind of list
    assert(!take(other, 1003u));
    other = ok;
    other[0] = other[1] = 0xffu;                                           // a length behind the end
    assert(!take(other, 1003u));
    assert(take(ok, 1010u) && p.idle() && p.answered == 1u && p.value(1010u) == 40u);

    // Ten seconds of rest, however often programs ask
    for (uint64_t t = 1010u; t < 1000u + kAskEveryMs; t += 100u) {
        assert(!p.want(t) && p.value(t) == 40u);
        tick(t);
    }
    assert(out == 1u);
    // Then the next question. Until its answer is there the known value stays, for twenty seconds at most
    assert(p.want(1000u + kAskEveryMs) && p.value(1000u + kAskEveryMs) == 40u);
    tick(1000u + kAskEveryMs);
    assert(out == 2u && !p.want(1000u + kAskEveryMs + kWaitMs));           // the program has waited long enough
    assert(p.value(1009u + 2u * kAskEveryMs) == 40u && p.value(1010u + 2u * kAskEveryMs) == 0u);
    assert(p.want(1000u + 2u * kAskEveryMs));                              // no answer came: the next question comes after ten seconds all the same
    tick(1001u + 2u * kAskEveryMs);
    assert(out == 3u && take(stats(1u, 36u), 21002u) && p.value(21002u) == 36u);

    // Dark, asleep or not connected when the thread comes to it; the command did not go out: counted, and the next program may ask at once
    may = false;
    assert(p.want(40000u));
    tick(40001u);
    assert(out == 3u && p.idle() && p.unsent == 1u);
    may = true;
    works = false;
    assert(p.want(40002u));
    tick(40003u);
    assert(out == 3u && p.idle() && p.unsent == 2u);
    works = true;
    // The radio slept while the question waited: it is not sent afterwards, and stands in nobody's way
    assert(p.want(50000u));
    tick(50000u + kWaitMs);
    assert(out == 3u && p.idle() && p.late == 1u && p.asked == 3u);
    assert(p.want(50001u + kWaitMs) && !p.idle());
    p.forget();
    // The two threads read the clock in the other order: the question is as good as any
    assert(p.want(60001u));
    tick(60000u);
    assert(out == 4u && p.late == 1u && take(ok, 60000u) && p.value(59999u) == 40u);

    // A power that nobody has: not known, and counted
    const uint32_t strange[] = { 0u, 61u, 0xffffffffu };
    uint64_t t = 100000u;
    for (uint32_t half : strange) {
        assert(p.want(t));
        tick(t);
        assert(take(stats(1u, half), t) && p.value(t) == 0u);
        t += kAskEveryMs;
    }
    assert(p.odd == 3u);
    // Another network
    assert(p.want(t));
    tick(t);
    assert(take(ok, t) && p.value(t) == 40u);
    p.start();
    assert(p.value(t) == 0u && p.want(t + 1u));

    // dBm = 10 * log10(mW)
    assert(milliwatt(0u) == 1u && milliwatt(20u) == 10u && milliwatt(35u) == 56u && milliwatt(40u) == 100u && milliwatt(46u) == 200u && milliwatt(60u) == 1000u);
}

void answers() {
    uint32_t w[13], n;
    Link l = { true, word(4, kB160, kG08, 9, 2), -93, 40u };
    assert(answer(8, l, w, &n) == kNumber && w[0] == 1922u);               // 1921.6 Mbit/s
    assert(answer(57, l, w, &n) == kNumber && w[0] == 9u);
    assert(answer(353, l, w, &n) == kNumber && w[0] == 2u);
    assert(answer(195, l, w, &n) == kWords && n == 5u && w[0] == 1u && w[1] == 9u && w[2] == 2u && w[3] == 160u && w[4] == 800u);
    assert(answer(17, l, w, &n) == kWords && n == 13u && w[0] == 1u && w[1] == 1u && w[2] == 0u);
    for (uint32_t i = 3u; i < 13u; ++i) assert(static_cast<int32_t>(w[i]) == -93);
    assert(answer(7, l, w, &n) == kWords && n == 3u && w[0] == 1u && w[1] == 1u && w[2] == 100u);
    const int32_t others[] = { 1, 4, 14, 16, 103 };
    for (int32_t t : others) assert(answer(t, l, w, &n) == kNotMine);

    // 802.11a has no modulation index
    l.word = word(0, kB20, kG08, 4, 1);
    assert(answer(8, l, w, &n) == kNumber && w[0] == 54u && answer(353, l, w, &n) == kNumber && w[0] == 1u);
    assert(answer(57, l, w, &n) == kUnknown && answer(195, l, w, &n) == kUnknown);

    // Nothing reported yet, and not connected: no number is made up
    const int32_t mine[] = { 7, 17, 57, 195, 353 };
    const Link none = { true, 0u, 0, 0u }, down = { false, word(4, kB160, kG08, 9, 2), -93, 40u };
    for (const Link &x : { none, down }) {
        assert(answer(8, x, w, &n) == kNumber && w[0] == 0u);
        for (int32_t t : mine) assert(answer(t, x, w, &n) == kUnknown && n == 0u);
    }
}

// The elements of an access point, IEEE 802.11-2020 9.4.2: rates (1), HT capabilities (45, 26 bytes), VHT capabilities (191, 12 bytes), HE capabilities
// (255, extension 35)
Bytes elements(bool ht, bool vht, bool he) {
    Bytes b = { 1u, 8u, 0x8cu, 0x12u, 0x98u, 0x24u, 0xb0u, 0x48u, 0x60u, 0x6cu };
    const auto add = [&b](uint8_t id, uint8_t len, uint8_t first) { b.push_back(id); b.push_back(len); b.push_back(first); b.resize(b.size() + len - 1u); };
    if (ht) add(45u, 26u, 0xefu);
    if (vht) add(191u, 12u, 0xb2u);
    if (he) add(255u, 30u, 35u);
    return b;
}
bool oldKind(const Bytes &b) { return opd2515_wpa2::parseApSecurity(b.data(), size(b)).oldKind; }

// As the driver uses it: join, frames, requests
void connection() {
    assert(oldKind(elements(false, false, false)));
    assert(!oldKind(elements(true, false, false)) && !oldKind(elements(true, true, true)) && !oldKind(elements(false, false, true)));

    Radio g;
    uint32_t w[13], n;
    assert(g.on);                                                          // what works is switched on
    const uint32_t at54 = word(0, kB20, kG08, 4, 1), fast = word(4, kB80, kG08, 11, 2);
    // An access point with 802.11a only: its rates are the basic ones, and they are the rate of the connection
    g.join(oldKind(elements(false, false, false)));
    assert(g.tell(8, true, 1000u, w, &n) == kNumber && w[0] == 0u && g.unknown[1] == 1u);
    g.rate.take(desc(0u, at54).w, true);
    assert(g.tell(8, true, 1000u, w, &n) == kNumber && w[0] == 54u && g.given[1] == 1u);
    assert(g.tell(353, true, 1000u, w, &n) == kNumber && w[0] == 1u);
    assert(g.tell(57, true, 1000u, w, &n) == kUnknown && g.unknown[3] == 1u);

    // Then one with 802.11ax: nothing is left of the one before, and a basic rate is not its rate
    feed(g.noise, 40u, -56);
    assert(g.power.want(1000u));
    g.power.tick(1000u, [] { return true; }, [] { return true; });
    const Bytes ok = stats(1u, 40u);
    assert(g.power.take(ok.data(), size(ok), 1000u));
    assert(g.tell(17, true, 1000u, w, &n) == kWords && g.tell(7, true, 1000u, w, &n) == kWords && w[2] == 100u);
    assert(g.tell(7, true, 20999u, w, &n) == kWords && g.tell(7, true, 21000u, w, &n) == kUnknown);   // nobody asked again: too old after 20 s
    g.join(oldKind(elements(true, true, true)));
    const int32_t all[] = { 7, 8, 17, 57, 195, 353 };
    for (int32_t t : all) assert(g.tell(t, true, 1001u, w, &n) == (t == 8 ? kNumber : kUnknown) && n == 0u && (t != 8 || w[0] == 0u));
    g.rate.take(desc(0u, at54).w, true);
    assert(g.tell(8, true, 1001u, w, &n) == kNumber && w[0] == 0u);
    g.rate.take(desc(0u, fast).w, true);
    assert(g.tell(8, true, 1001u, w, &n) == kNumber && w[0] == 1201u);
    assert(g.given[0] == 2u && g.unknown[0] == 2u && g.given[2] == 1u && g.unknown[2] == 1u && g.unknown[4] == 1u && g.given[5] == 1u && g.unknown[5] == 1u);

    // Switched off: every request goes to the answers from before
    g.on = false;
    for (int32_t t : all) assert(g.tell(t, true, 1001u, w, &n) == kNotMine);
    assert(g.given[0] == 2u);
}

} // namespace

int main() {
    rates();
    lastFrame();
    noise();
    power();
    answers();
    connection();
    puts("wifi_rate_host_test: ok");
}
