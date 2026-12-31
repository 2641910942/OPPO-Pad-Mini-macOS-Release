// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors.
// Opd2515WifiRate.h - the numbers of macOS's Wi-Fi details: rate, modulation, streams, noise and power, each as the chip reports it.
//
// - Rate, modulation (MCS), streams (NSS), width, guard interval: a word about the frame that was sent, in the ring that gives its buffer back. The
//   driver empties that ring anyway. Layout: fw-api, wbm2sw_completion_ring_tx.h and tx_rate_stats_info.h (word 5).
// - Noise: with every management frame of the access point the firmware reports the signal above the noise (dB) and the sum of that and the noise
//   floor (dBm): wmi_mgmt_rx_hdr in wmi_unified.h, `snr` and `rssi`. The difference is the noise floor that the firmware counts with; the stock driver
//   subtracts the same way (wlan_hdd_stats.c, wlan_hdd_update_rssi). Whether the firmware measures it or has a fixed one is not written anywhere:
//   `s6 wifi rate` shows both numbers, and the range over all networks and channels. The field for it in the statistics below is 0 on this tablet.
// - Power: `chan_tx_pwr` of the firmware's statistics (wmi_pdev_stats), the highest power it allows itself on this channel, in half dBm (as Linux's
//   ath11k reads it, ath11k_mac_op_get_txpower). Only this one has to be asked for; see Power.
// - What nobody has reported is unknown, and macOS is told so.
//
// Rates: IEEE 802.11-2020 19.3.5 and 21.5, 802.11ax-2021 27.5: data tones * coded bits per tone * streams / symbol time.
// Requests and answers of macOS: the structures of apple80211_ioctl.h (as published in OpenIntelWireless/itlwm).
// No kernel dependencies: the driver and tests/wifi_rate_host_test.cpp compile this file.
#pragma once
#include <stdint.h>
#include <string.h>
#include "Opd2515WifiProto.h"
#include "Opd2515WifiScan.h"

namespace opd2515_rate {

enum Kind : uint8_t { kNone = 0, kCck, kOfdm, kHt, kVht, kHe };   // 802.11b, a/g, n, ac, ax

struct Rate {
    Kind     kind = kNone;
    uint8_t  mcs = 0u;       // as each standard counts: 802.11n has the streams in it (8 = the first with two)
    uint8_t  nss = 0u;
    uint16_t mhz = 0u;
    uint16_t giNs = 0u;
    uint32_t k100 = 0u;      // 100 kbit/s
    bool modern() const { return kind >= kHt; }
};

// Data tones of the whole channel or, for 802.11ax, of the part of it that the frame had (`ruTones`, 0 = the whole). 0: there is no such channel.
inline uint32_t dataTones(Kind kind, uint32_t mhz, uint32_t ruTones) {
    if (kind != kHe) return mhz == 20u ? 52u : mhz == 40u ? 108u : mhz == 80u ? 234u : mhz == 160u ? 468u : 0u;
    if (ruTones == 0u) ruTones = mhz == 20u ? 242u : mhz == 40u ? 484u : mhz == 80u ? 996u : mhz == 160u ? 1992u : 0u;
    static const uint16_t kRu[7][2] = { { 26u, 24u }, { 52u, 48u }, { 106u, 102u }, { 242u, 234u }, { 484u, 468u }, { 996u, 980u }, { 1992u, 1960u } };
    for (const auto &r : kRu) if (r[0] == ruTones) return r[1];
    return 0u;
}

// The word of the hardware. False: it did not fill it in, or it says something that does not exist. Pairs that a standard leaves out (802.11ac with
// MCS 9 in 20 MHz, 802.11n in 80 MHz) are calculated like all others.
inline bool decode(uint32_t word, Rate *out) {
    *out = Rate{};
    if ((word & 1u) == 0u) return false;
    static const uint16_t kMhz[4] = { 20u, 40u, 80u, 160u }, kGi[4] = { 800u, 400u, 1600u, 3200u };
    static const uint8_t kOfdmCode[8] = { 48u, 24u, 12u, 6u, 54u, 36u, 18u, 9u };      // Mbit/s in the order of the PLCP code of 802.11a, 8 to 15
    static const uint8_t kCckCode[7] = { 110u, 55u, 20u, 10u, 110u, 55u, 20u };        // 100 kbit/s, long and short preamble
    static const uint8_t kBits12[12] = { 6u, 12u, 18u, 24u, 36u, 48u, 54u, 60u, 72u, 80u, 90u, 100u };   // coded bits per tone, times 12
    const uint32_t width = (word >> 1) & 7u, type = (word >> 4) & 0xfu, mcs = (word >> 12) & 0xfu;
    if (width >= 4u) return false;
    Rate r;
    r.mhz = kMhz[width];
    r.giNs = kGi[(word >> 10) & 3u];
    r.nss = static_cast<uint8_t>((word >> 29) + 1u);
    if (type <= 1u) {
        if (mcs >= (type == 0u ? 8u : 7u)) return false;
        r.kind = type == 0u ? kOfdm : kCck;
        r.nss = 1u;
        r.giNs = type == 0u ? 800u : 0u;
        r.k100 = type == 0u ? kOfdmCode[mcs] * 10u : kCckCode[mcs];
        *out = r;
        return true;
    }
    r.kind = type == 2u || type == 8u ? kHt : type == 3u ? kVht : type == 4u ? kHe : kNone;
    const bool he = r.kind == kHe;
    if (r.kind == kNone || mcs > (r.kind == kHt ? 7u : 11u) || r.nss > 4u || (he ? r.giNs == 400u : r.giNs > 800u)) return false;
    const uint32_t tones = dataTones(r.kind, r.mhz, he && ((word >> 16) & 1u) ? (word >> 17) & 0xfffu : 0u);
    if (tones == 0u) return false;
    const uint32_t time12 = 12u * ((he ? 12800u : 3200u) + r.giNs);
    r.k100 = static_cast<uint32_t>((static_cast<uint64_t>(tones) * kBits12[mcs] * r.nss * 10000u + time12 / 2u) / time12);
    r.mcs = static_cast<uint8_t>(r.kind == kHt ? mcs + 8u * (r.nss - 1u) : mcs);
    *out = r;
    return true;
}

// The last data frame of the connection. A reader takes one whole word.
struct Last {
    volatile uint32_t word = 0u;                         // 0 = no frame since the join
    bool     old = false;                                // the access point is 802.11a, b or g
    uint32_t good = 0u;
    uint32_t empty = 0u, odd = 0u, slow = 0u, other = 0u; // left out: no rate in it, one that does not exist, a basic rate, given back by somebody else

    void start(bool oldKind) { old = oldKind; word = 0u; }
    // `desc`: the eight words of the ring. `ours`: a frame of this connection.
    void take(const uint32_t *desc, bool ours) {
        if (!ours) return;
        if ((desc[2] & 7u) != 0u) { other++; return; }   // only the queue manager (0) fills the rate in
        const uint32_t w = desc[5];
        if (w != 0u && w == word) { good++; return; }    // most frames repeat the one before
        Rate r;
        if ((w & 1u) == 0u) { empty++; return; }
        if (!decode(w, &r)) { odd++; return; }
        // Keys, address resolution and the like go out at a basic rate on every connection: that is not its rate
        if (!r.modern() && !old) { slow++; return; }
        good++;
        word = w;
    }
};

// The noise floor, from the head of WMI_MGMT_RX_EVENTID
struct Noise {
    volatile int32_t dbm = 0;                            // 0 = not known
    int32_t  snr = 0, rssi = 0;                          // of the same frame, as the firmware gave them
    uint32_t good = 0u;                                  // since the join
    int32_t  low = 0, high = 0;                          // over every network on every channel, since the start of the driver
    uint32_t all = 0u;
    uint32_t odd = 0u, elsewhere = 0u;                   // left out: not filled in or impossible; ours, but heard on another channel (during a scan)

    void start() { dbm = 0; snr = rssi = 0; good = 0u; }
    // `len`: length of the first element without the four bytes before it. `frame`: the frame itself, `bssid`: the access point of the connection.
    void take(const uint8_t *tlvs, uint32_t len, const uint8_t *frame, uint32_t frameLen, const uint8_t *bssid, bool onChannel) {
        if (len < 0x30u || frameLen < 24u) { odd++; return; }
        const int32_t above = static_cast<int32_t>(opd2515_wmi::rdLe32(tlvs + 0x08u)), sum = static_cast<int32_t>(opd2515_wmi::rdLe32(tlvs + 0x30u));
        const bool possible = sum < 0 && sum >= -128 && above >= 0 && above <= 128;
        const int32_t floor = possible ? sum - above : 0;
        if (floor < -120 || floor > -60) { odd++; return; }     // an ideal receiver has -101 dBm in 20 MHz
        if (all == 0u || floor < low) low = floor;
        if (all == 0u || floor > high) high = floor;
        all++;
        if (memcmp(frame + 16u, bssid, 6u) != 0) return;
        if (!onChannel) { elsewhere++; return; }
        snr = above;
        rssi = sum;
        good++;
        dbm = floor;
    }
};

// The highest power on this channel. The firmware has to be asked, with one short command that has one event as its answer. So: only when a program wants
// to know it, and once in ten seconds at most. The program waits for the answer.
constexpr uint32_t kAskEveryMs = 10000u;
constexpr uint32_t kWaitMs     = 60u;

struct Power {
    enum Step : uint32_t { kIdle = 0, kWanted, kSent };
    uint32_t step = kIdle;                               // the program and the thread of the driver both look at it
    volatile uint32_t halfDbm = 0u;                      // 0 = not known
    volatile uint64_t askedMs = 0u, answeredMs = 0u;     // 0 = never
    uint32_t asked = 0u, answered = 0u;
    uint32_t late = 0u, unsent = 0u, odd = 0u;           // questions that nobody waited for any more, that could not go out; answers without a possible power

    uint32_t at() const { return __atomic_load_n(&step, __ATOMIC_ACQUIRE); }
    void go(Step next) { __atomic_store_n(&step, static_cast<uint32_t>(next), __ATOMIC_RELEASE); }
    bool idle() const { return at() == kIdle; }
    // Two threads read the clock, so `now` can be a little before `then`
    static uint64_t age(uint64_t then, uint64_t now) { return now > then ? now - then : 0u; }

    // A question that never went out has cost nothing: the next program may ask at once. The time goes last: a program that asks between the two then
    // does not wait, but its question cannot be wiped out with its time still standing, which would keep everybody from asking for ten seconds.
    void forget() { go(kIdle); __atomic_store_n(&askedMs, 0u, __ATOMIC_RELEASE); }
    void start() { __atomic_store_n(&answeredMs, 0u, __ATOMIC_RELEASE); forget(); }
    // A program wants to know. True: the answer is on its way.
    bool want(uint64_t now) {
        const uint64_t last = __atomic_load_n(&askedMs, __ATOMIC_ACQUIRE);
        if (last != 0u && age(last, now) < kAskEveryMs) return !idle() && age(last, now) < kWaitMs;
        askedMs = now;
        go(kWanted);
        return true;
    }
    // The thread of the driver, every round. `may`: connected, awake, lit? `send` gives the command away; false = it could not.
    template <typename May, typename Send> void tick(uint64_t now, May may, Send send) {
        if (at() != kWanted) return;
        if (age(askedMs, now) >= kWaitMs) { ++late; forget(); return; }   // as after a sleep
        if (!may() || !send()) { ++unsent; forget(); return; }
        ++asked;
        go(kSent);
    }
    // The last answer, for twenty seconds
    // The time is written last and read first: whoever sees it sees the number that belongs to it, or a newer one.
    uint32_t value(uint64_t now) const {
        const uint64_t when = __atomic_load_n(&answeredMs, __ATOMIC_ACQUIRE);
        return when != 0u && age(when, now) < 2u * kAskEveryMs ? __atomic_load_n(&halfDbm, __ATOMIC_RELAXED) : 0u;
    }
    // WMI_UPDATE_STATS_EVENTID: how many entries of each kind, then all entries as one array of bytes, that of the radio first. True: this is the answer
    // that somebody waits for. The firmware also sends one without entries by itself when a connection ends.
    bool take(const uint8_t *tlvs, uint32_t len, uint64_t now) {
        if (at() != kSent || len < 12u || opd2515_wmi::rdLe32(tlvs + 8u) == 0u) return false;
        const uint32_t list = 4u + (((opd2515_wmi::rdLe32(tlvs) & 0xffffu) + 3u) & ~3u);
        if (list > len || len - list < 4u + 28u) return false;
        const uint32_t head = opd2515_wmi::rdLe32(tlvs + list);
        if ((head >> 16) != opd2515_wmi::kTlvArrayByte || (head & 0xffffu) < 28u) return false;
        const uint32_t half = opd2515_wmi::rdLe32(tlvs + list + 4u + 24u);   // the seventh word of wmi_pdev_stats
        const bool possible = half != 0u && half <= 60u;                     // 30 dBm: nobody allows such a device more
        if (!possible) ++odd;
        __atomic_store_n(&halfDbm, possible ? half : 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&answeredMs, now, __ATOMIC_RELEASE);
        ++answered;
        go(kIdle);
        return true;
    }
};

// 10 ^ (dBm / 10); half a dBm more is 1.122018 times as much
inline uint32_t milliwatt(uint32_t halfDbm) {
    uint64_t uw = 1000000u;
    for (uint32_t i = 0u; i < halfDbm && i < 60u; ++i) uw = uw * 1122018u / 1000000u;
    return static_cast<uint32_t>((uw + 500000u) / 1000000u);
}

struct Link {
    bool     up;             // connected
    uint32_t word;           // of the last data frame, 0 = none yet
    int32_t  noiseDbm;       // 0 = not known
    uint32_t halfDbm;        // 0 = not known
};

enum Way : uint8_t { kNotMine, kUnknown, kNumber, kWords };   // another request; no value; w[0] is the number; `count` words of `w` are the structure

// The answer to one request, `w` has room for 13 words
inline Way answer(int32_t type, const Link &link, uint32_t *w, uint32_t *count) {
    using namespace opd2515_a80211;
    Rate r;
    const bool known = link.up && decode(link.word, &r);
    *count = 0u;
    switch (type) {
    case kRate:
        w[0] = known ? (r.k100 + 5u) / 10u : 0u;  // 0 = no frame yet, or not connected: CoreWLAN says the same with it
        return kNumber;
    case kMcs:
        if (!known || !r.modern()) return kUnknown;
        w[0] = r.mcs;
        return kNumber;
    case kMcsVht:                                 // apple80211_mcs_vht_data: version, index, streams, MHz, ns
        if (!known || !r.modern()) return kUnknown;
        w[0] = 1u; w[1] = r.mcs; w[2] = r.nss; w[3] = r.mhz; w[4] = r.giNs;
        *count = 5u;
        return kWords;
    case kNss:
        if (!known) return kUnknown;
        w[0] = r.nss;
        return kNumber;
    case kNoise:                                  // apple80211_noise_data: version, one radio, dBm; the rest are values of its antennas and their sum
        if (!link.up || link.noiseDbm == 0) return kUnknown;
        w[0] = 1u; w[1] = 1u; w[2] = 0u;
        for (uint32_t i = 3u; i < 13u; ++i) w[i] = static_cast<uint32_t>(link.noiseDbm);
        *count = 13u;
        return kWords;
    case kTxPower:                                // apple80211_txpower_data: version, unit (1 = milliwatt), value
        if (!link.up || link.halfDbm == 0u) return kUnknown;
        w[0] = 1u; w[1] = 1u; w[2] = milliwatt(link.halfDbm);
        *count = 3u;
        return kWords;
    default:
        return kNotMine;
    }
}

// All of it, as the driver keeps it
struct Radio {
    volatile bool on = true;                             // `s6 wifi rate 0|1`. False: macOS gets the fixed numbers from before.
    Last  rate;
    Noise noise;
    Power power;
    static constexpr int32_t kAsks[6] = { opd2515_a80211::kTxPower, opd2515_a80211::kRate, opd2515_a80211::kNoise,
                                          opd2515_a80211::kMcs, opd2515_a80211::kMcsVht, opd2515_a80211::kNss };
    uint32_t given[6] = {}, unknown[6] = {};             // how often macOS got a number, and how often none

    // A join begins: nothing of the network before is left. `oldKind`: the access point is 802.11a, b or g. The driver empties the ring of the sent frames
    // before. Only a frame of the old network that the chip gives back even later still counts, until the first data frame of the new one.
    void join(bool oldKind) {
        rate.start(oldKind);
        noise.start();
        power.start();
    }
    Way tell(int32_t type, bool up, uint64_t now, uint32_t *w, uint32_t *count) {
        *count = 0u;
        if (!on) return kNotMine;
        const Link link = { up, rate.word, noise.dbm, power.value(now) };
        const Way way = answer(type, link, w, count);
        for (uint32_t i = 0u; i < 6u; ++i)
            if (kAsks[i] == type) ++(way == kUnknown || (type == opd2515_a80211::kRate && w[0] == 0u) ? unknown : given)[i];
        return way;
    }
};

} // namespace opd2515_rate
