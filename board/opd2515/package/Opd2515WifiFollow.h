// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opd2515WifiFollow.h: the access point moves to another channel and the station goes with it, instead of losing it and joining again.
// No kernel, no radio in here; also built by tests/wifi_follow_host_test.cpp.
//
// The firmware counts the beacons of the announcement by itself once it has been told to (WMI_CSA_OFFLOAD_ENABLE). When it is time it hands the
// elements of the announcement to the driver (WMI_CSA_HANDLING_EVENTID), which starts the interface again on the new channel; association and keys
// stay. The stock driver does it in the same order: wma_csa_offload_handler (wma_features.c), lim_handle_sta_csa_param
// (lim_send_sme_rsp_messages.c), wma_set_bw_n_phy_mode (wma_dev_if.c) in qcacld-3.0.
#pragma once
#include <stdint.h>
#include <string.h>

#include "Opd2515WifiProto.h"

namespace opd2515_follow {

// ---- What the firmware understands ----
constexpr uint32_t kWmiCmdCsaOffload = 0x0001a001u, kTlvCsaOffload = 0x0092u, kCsaOffloadBytes = 12u;
constexpr uint32_t kWmiEvtCsaHandling = 0x0001a001u;   // 0x1a002 only says that there is an announcement: the access point is still where it was
constexpr uint32_t kServiceCsaOffload = 20u;

// WMI_CSA_EVENT_STATUS_INDICATION_CMDID, "accept: 1 reject: 0" (wmi_unified.h). The stock driver says 0 each time it does nothing with such an
// event, and never 1. What the firmware does with it is not in the public source; it hears the same from us.
constexpr uint32_t kWmiCmdCsaStatus = 0x00005036u, kTlvCsaStatus = 0x04b6u, kCsaStatusBytes = 12u;

inline void buildThree(uint8_t out[12], uint32_t tag, uint32_t vdevId, uint32_t value) {
    opd2515_wmi::wrLe32(out, opd2515_wmi::makeTlvHdr(tag, 8u));
    opd2515_wmi::wrLe32(out + 4u, vdevId);
    opd2515_wmi::wrLe32(out + 8u, value);
}
inline void buildCsaOffload(uint8_t out[kCsaOffloadBytes], uint32_t vdevId, bool on) { buildThree(out, kTlvCsaOffload, vdevId, on ? 1u : 0u); }
inline void buildCsaReject(uint8_t out[kCsaStatusBytes], uint32_t vdevId) { buildThree(out, kTlvCsaStatus, vdevId, 0u); }

// WMI_SERVICE_READY_EVENTID lists the first 128 services with four in each word (WMI_SERVICE_IS_ENABLED in wmi_services.h).
inline bool firmwareCounts(const uint8_t *words, uint32_t bytes) {
    const uint32_t at = kServiceCsaOffload / 4u * 4u;
    return words && at + 4u <= bytes && ((opd2515_wmi::rdLe32(words + at) >> (kServiceCsaOffload % 4u)) & 1u) != 0u;
}

// ---- What the announcement says (IEEE 802.11-2020 9.4.2.18, 9.4.2.52, 9.4.2.160, 9.4.2.162) ----
struct Announcement {
    bool    ours;                // our access point is the sender
    bool    present;
    uint8_t channel;
    uint8_t opClass;             // 0: not given
    bool    wide;                // element 194 is there, by itself or inside element 196
    uint8_t width, seg0, seg1;   // what it says
};

inline void readWide(const uint8_t *b, Announcement &a) {
    if (a.wide) return;
    a.wide = true;
    a.width = b[0]; a.seg0 = b[1]; a.seg1 = b[2];
}

inline void readElements(const uint8_t *ies, uint32_t len, Announcement &a) {
    for (uint32_t at = 0u; ies && at + 2u <= len;) {
        const uint8_t id = ies[at], n = ies[at + 1u];
        const uint8_t *b = ies + at + 2u;
        if (at + 2u + n > len) break;
        if (id == 37u && n == 3u && !a.present) { a.present = true; a.channel = b[1]; }
        if (id == 60u && n == 4u) { a.present = true; a.opClass = b[1]; a.channel = b[2]; }   // the extended one knows the band, too
        if (id == 194u && n == 3u) readWide(b, a);
        for (uint32_t in = 0u; id == 196u && in + 2u <= n; in += 2u + b[in + 1u]) {
            if (b[in] == 194u && b[in + 1u] == 3u && in + 5u <= n) readWide(b + in + 2u, a);
        }
        at += 2u + n;
    }
}

// wmi_csa_event_fixed_param: sender at +0x10; element 37 at +0x18, 60 at +0x20, 194 at +0x28, 196 at +0x3c with at most 20 bytes, or whole in an
// array of bytes behind the 0x6c bytes; which of them are there at +0x34 (bits 0, 1, 2, 5 and 6)
inline Announcement parseSwitchEvent(const uint8_t *tlvs, uint32_t len, const uint8_t ap[6]) {
    Announcement a = {};
    if (!tlvs || len < 0x38u || memcmp(tlvs + 0x10u, ap, 6u) != 0) return a;
    a.ours = true;
    const uint32_t there = opd2515_wmi::rdLe32(tlvs + 0x34u);
    if (there & 0x01u) readElements(tlvs + 0x18u, 8u, a);
    if (there & 0x02u) readElements(tlvs + 0x20u, 8u, a);
    if (there & 0x04u) readElements(tlvs + 0x28u, 8u, a);
    if ((there & 0x40u) && len >= 0x70u) {
        const uint32_t h = opd2515_wmi::rdLe32(tlvs + 0x6cu), n = h & 0xffffu;
        if ((h >> 16) == opd2515_wmi::kTlvArrayByte && 0x70u + n <= len) readElements(tlvs + 0x70u, n, a);
    }
    if ((there & 0x20u) && len >= 0x50u) readElements(tlvs + 0x3cu, 0x14u, a);
    return a;
}

// With protected management frames an announcement in an action frame without protection is somebody else's. A beacon has none in any case.
// The first word is the frame control and the duration.
inline bool believable(const uint8_t *tlvs, uint32_t len, bool pmf) {
    if (!tlvs || len < 0x08u) return false;
    const uint32_t control = opd2515_wmi::rdLe32(tlvs + 4u), kind = control & 0xfcu;
    return !pmf || (kind != 0xd0u && kind != 0xe0u) || (control & 0x4000u) != 0u;
}

// IEEE 802.11-2020 table E-4, the classes that are the same in all countries. 0: another class, known only together with a country.
struct OpClass { uint32_t widthMhz; uint8_t band; };   // band: 2, 5, 6 GHz

inline OpClass opClass(uint8_t c) {
    if (c == 81u || c == 82u) return { 20u, 2u };
    if (c == 83u || c == 84u) return { 40u, 2u };
    if (c == 115u || c == 118u || c == 121u || c == 124u || c == 125u) return { 20u, 5u };
    if (c >= 116u && c <= 127u) return { 40u, 5u };
    if (c == 128u || c == 130u) return { 80u, 5u };
    if (c == 129u) return { 160u, 5u };
    if (c >= 131u && c <= 137u) return { 20u, 6u };
    return { 0u, 0u };
}

// The width that the access point will have. A wider one than 40 MHz has an element of its own. When there is neither that nor a class the stock
// driver starts with 40, too, but corrects it from the beacons on the new channel (sch_beacon_process.c); here it stays 40 until the next join.
inline uint32_t announcedWidth(const Announcement &a) {
    auto off = [&a](uint8_t centre) { return centre > a.channel ? centre - a.channel : a.channel - centre; };
    auto in80 = [&off](uint8_t centre) { return off(centre) == 2 || off(centre) == 6; };
    auto in160 = [&off, &in80](uint8_t centre) { return in80(centre) || off(centre) == 10 || off(centre) == 14; };
    if (a.wide) {
        if (a.width == 0u) return 40u;
        if (a.width == 1u && in80(a.seg0)) {
            const int apart = a.seg1 > a.seg0 ? a.seg1 - a.seg0 : a.seg0 - a.seg1;
            return a.seg1 != 0u && apart == 8 && in160(a.seg1) ? 160u : 80u;   // farther apart: two halves of 80, this radio takes the first
        }
        if (a.width == 2u && in160(a.seg0)) return 160u;
        if (a.width == 3u && in80(a.seg0)) return 80u;
        // a middle that does not go with the channel: as if it were not there
    }
    const uint32_t byClass = opClass(a.opClass).widthMhz;
    return byClass ? byClass : 40u;
}

inline uint32_t centre40(uint32_t mhz) {
    const uint32_t from = mhz >= 5180u && mhz <= 5320u ? 5180u : (mhz >= 5500u && mhz <= 5720u ? 5500u : (mhz >= 5745u && mhz <= 5805u ? 5745u : 0u));
    return from ? from + (mhz - from) / 40u * 40u + 10u : 0u;
}

// ---- Where to ----
enum What : uint8_t {
    kGo = 0,
    kStay,     // the channel that it is on, or no announcement at all
    kLeave,    // to another band or a channel that does not exist: this connection is over. (The stock driver goes along between 2.4 and 5 GHz.)
};

struct Goal {
    What     what;
    uint32_t mhz, widthMhz;
};

struct Link {
    uint32_t mhz;
    uint32_t joinWidthMhz;   // what the association has told the access point: it never sends wider frames
};

inline uint32_t fit(uint32_t mhz, uint32_t widthMhz) {
    if (widthMhz >= 160u && opd2515_wmi::he160CenterFreqMhz(mhz)) return 160u;
    if (widthMhz >= 80u && opd2515_wmi::vht80CenterFreqMhz(mhz)) return 80u;
    return widthMhz >= 40u && centre40(mhz) ? 40u : 20u;
}

// toMhz: the channel's frequency in the band of the link, 0 = none
inline Goal goal(const Announcement &a, const Link &link, uint32_t toMhz) {
    if (!a.present || a.channel == 0u) return { kStay, 0u, 0u };
    const uint8_t band = link.mhz < 4900u ? 2u : (link.mhz < 5935u ? 5u : 6u), told = opClass(a.opClass).band;
    if (toMhz == 0u || (told && told != band)) return { kLeave, 0u, 0u };
    // Another width alone changes nothing. The access point is heard on this channel in any case, so nobody would notice that such an announcement
    // was forged, and each one could make the connection narrower.
    if (toMhz == link.mhz) return { kStay, 0u, 0u };
    const uint32_t wide = announcedWidth(a);
    return { kGo, toMhz, fit(toMhz, wide < link.joinWidthMhz ? wide : link.joinWidthMhz) };
}

// ---- What the firmware is told ----
// WLAN_PHY_MODE in wlan_defs.h; the frames stay of the kind that was agreed on with the access point
enum Kind : uint8_t { kHt = 0, kVht, kHe };

inline uint32_t phyMode(Kind kind, uint32_t mhz, uint32_t widthMhz) {
    static const uint8_t kFive[3][4] = { { 4u, 6u, 6u, 6u }, { 8u, 9u, 10u, 10u }, { 16u, 17u, 18u, 20u } };
    if (mhz < 4900u) return kind == kHe ? 21u : 5u;
    return kFive[kind][widthMhz >= 160u ? 3u : (widthMhz >= 80u ? 2u : (widthMhz >= 40u ? 1u : 0u))];
}

// WMI_VDEV_RESTART_REQUEST_CMDID: the start of a join without the last three parts and without the bit for protected frames (send_vdev_start_cmd_tlv)
constexpr uint32_t kRestartBytes = 0xacu;

inline void buildRestart(uint8_t out[0xc0], const Goal &g, Kind kind, const uint8_t *ssid, uint8_t ssidLen, uint32_t beaconInt, uint32_t heOps) {
    uint32_t mid = 0u, mid160 = 0u;
    if (g.widthMhz == 40u) mid = centre40(g.mhz);
    if (g.widthMhz >= 80u) mid = opd2515_wmi::vht80CenterFreqMhz(g.mhz);
    if (g.widthMhz >= 160u) mid160 = opd2515_wmi::he160CenterFreqMhz(g.mhz);
    opd2515_wmi::buildWmiVdevStartCmd(out, 0u, g.mhz, phyMode(kind, g.mhz, g.widthMhz), ssid, ssidLen, beaconInt, 0u, mid, mid160, heOps, false);
}

// The access point's entry in the firmware gets the new width, then the new kind of frames: WMI_PEER_CHWIDTH and WMI_PEER_PHYMODE
constexpr uint32_t kPeerParamWidth = 4u, kPeerParamPhyMode = 0xdu;

inline uint32_t peerWidth(uint32_t widthMhz) {   // enum wmi_channel_width
    return widthMhz >= 160u ? 3u : (widthMhz >= 80u ? 2u : (widthMhz >= 40u ? 1u : 0u));
}

// ---- The move ----
enum Outcome : uint8_t { kMoved = 0, kNotSent, kNoAnswer, kRefused, kNotUp, kOutcomes };

// After a move the access point has this long to be heard. With power save on the firmware should wake for every tenth beacon, about once a second:
// that follows from the listen interval of 10 that the join has told it, nobody has watched it.
constexpr uint32_t kHearMs = 8000u;
// Once an announcement has cost the connection, nothing that the same access point announces is believed for this long, whatever the channel: it
// may keep one in its beacons and stay where it is, and beacons can be forged. Also after a failure of our own firmware: not to follow is what
// happened without all this, to lose the connection again and again is worse. The last few access points are remembered, a network can have more
// than one.
constexpr uint32_t kDoubtMs = 600000u, kDoubts = 4u;

struct Follow {
    volatile uint32_t on = 0u;   // s6 tune wifi.follow
    volatile uint32_t ask = 0u;  // s6 wifi follow <channel>, taken by the Wi-Fi thread
    bool     counts;             // the firmware can count the beacons (until it starts again)
    bool     told;               // to do so on this connection
    bool     counting;           // it has been told to and not to stop since: the interface outlives a connection (until the firmware starts again)
    bool     due, watching;
    bool     madeUp;             // the newest announcement came from the test command
    bool     sayNo;              // the firmware is to hear that nothing comes of its last event
    struct { uint8_t ap[6]; bool set; uint64_t sinceMs; } doubts[kDoubts];   // stay over connections and starts of the firmware
    uint32_t joinWidthMhz;
    uint64_t movedMs;
    Announcement a;
    uint32_t events;             // announcements whose time has come, as the firmware says
    uint32_t foreign, ignored, doubted;   // not from our access point or not believable; with the switch off; not believed
    uint32_t stayed, left, silent, saidNo;
    uint32_t outcome[kOutcomes];
    uint32_t tookMs;             // the last move

    void linkDown() { told = due = watching = sayNo = false; ask = 0u; }
    void firmwareStarts() { linkDown(); counts = counting = false; }
    // Counting is wanted: said once on each connection. Not wanted: said only when it may still be counting.
    bool wants() const { return on != 0u && counts; }
    bool mustTell(bool want) const { return want ? !told : counting; }
    void hasTold(bool want) { told = counting = want; }
    void linkUp(uint32_t widthMhz) {
        linkDown();
        joinWidthMhz = widthMhz;
    }
    void nothing() { sayNo = sayNo || !madeUp; }   // nothing comes of the newest announcement
    // ap: the access point of the connection
    void announced(const Announcement &an, const uint8_t ap[6], uint64_t nowMs, bool test = false) {
        madeUp = test;
        if (!an.present) {
            foreign++;
            if (an.ours) nothing();
            return;
        }
        events++;
        if (!on) {
            ignored++;
            return nothing();
        }
        if (disbelieved(ap, nowMs)) {
            doubted++;
            return nothing();
        }
        a = an;   // the newest one counts, also while a move is under way
        due = true;
    }
    bool take() {
        const bool now = due;
        due = false;
        return now;
    }
    // io: bool restart(), the command; int answer(), the firmware's word on it: 0 started, 1 refused, -1 none; void peer(); bool up()
    template <typename Io>
    Outcome move(Io &io) {
        Outcome o = kMoved;
        if (!io.restart()) o = kNotSent;
        if (o == kMoved) {
            const int word = io.answer();
            if (word != 0) o = word < 0 ? kNoAnswer : kRefused;
        }
        if (o == kMoved) {
            io.peer();
            if (!io.up()) o = kNotUp;
        }
        outcome[o]++;
        return o;
    }
    bool disbelieved(const uint8_t ap[6], uint64_t nowMs) const {
        for (const auto &d : doubts)
            if (d.set && memcmp(d.ap, ap, 6u) == 0) return nowMs - d.sinceMs < kDoubtMs;
        return false;
    }
    void ledNowhere(const uint8_t ap[6], uint64_t nowMs) {
        uint32_t at = 0u;
        for (uint32_t i = 0u; i < kDoubts; ++i) {   // its own place, else a free one, else the oldest
            if (doubts[i].set && memcmp(doubts[i].ap, ap, 6u) == 0) {
                at = i;
                break;
            }
            if (doubts[at].set && (!doubts[i].set || doubts[i].sinceMs < doubts[at].sinceMs)) at = i;
        }
        memcpy(doubts[at].ap, ap, 6u);
        doubts[at].set = true;
        doubts[at].sinceMs = nowMs;
    }
    void forgetDoubts() {
        for (auto &d : doubts) d.set = false;
    }
    void moved(uint64_t nowMs) {
        movedMs = nowMs;
        watching = true;
    }
    void heard() { watching = false; }   // a beacon on the new channel
    // Nobody there: the announcement was wrong or came from somebody else. dataMs: when the last data from the access point was read. In the first
    // moment that may be what had arrived on the old channel.
    bool silence(uint64_t nowMs, uint64_t dataMs) {
        if (!watching) return false;
        if (dataMs > movedMs + 500u) watching = false;
        if (!watching || nowMs - movedMs < kHearMs) return false;
        watching = false;
        silent++;
        return true;
    }
};

} // namespace opd2515_follow
