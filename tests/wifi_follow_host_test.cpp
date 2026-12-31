// SPDX-License-Identifier: BSD-2-Clause-Patent
// Along with the access point to its new channel: what the announcement says, where the station goes and how wide, in which order the
// firmware hears it, and what happens when nobody is there (Opd2515WifiFollow.h).
// Expected values: IEEE 802.11-2020 (9.4.2.18, 9.4.2.52, 9.4.2.160, 9.4.2.162, table E-4); the numbers and places in the firmware's messages
// come from OPPO's public driver (fw-api/fw/wmi_unified.h, wmi_services.h, wlan_defs.h).
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "Opd2515WifiFollow.h"
#include "Opd2515WifiScan.h"

using namespace opd2515_follow;
using Bytes = std::vector<uint8_t>;

static const uint8_t kAp[6] = {0x06,0xbb,0xcc,0xdd,0xee,0xff}, kOther[6] = {0x06,0xbb,0xcc,0xdd,0xee,0xfe};

static void put32(Bytes &b, uint32_t at, uint32_t v) { for (int i = 0; i < 4; ++i) b[at + i] = uint8_t(v >> (8 * i)); }
static uint32_t get32(const Bytes &b, uint32_t at) { return b[at] | b[at+1] << 8 | b[at+2] << 16 | uint32_t(b[at+3]) << 24; }

// The firmware's message about an announcement, WMI_CSA_HANDLING_EVENTID
struct Event {
    Bytes b = Bytes(0x70, 0);
    uint32_t there = 0;
    Event() { put32(b, 0, 0x003a0068); memcpy(&b[0x10], kAp, 6); put32(b, 0x6c, 0x00110000); }
    Event &old(uint8_t channel) { return element(0x18, 1, { 37, 3, 1, channel, 1 }); }
    Event &extended(uint8_t cls, uint8_t channel) { return element(0x20, 2, { 60, 4, 1, cls, channel, 1 }); }
    Event &wide(uint8_t width, uint8_t seg0, uint8_t seg1) { return element(0x28, 4, { 194, 3, width, seg0, seg1 }); }
    Event &wrapper(const Bytes &inside) { Bytes e = { 196, uint8_t(inside.size()) }; e.insert(e.end(), inside.begin(), inside.end()); return element(0x3c, 0x20, e); }
    Event &longWrapper(const Bytes &inside) {
        Bytes e = { 196, uint8_t(inside.size()) };
        e.insert(e.end(), inside.begin(), inside.end());
        while (e.size() % 4) e.push_back(0);
        put32(b, 0x6c, 0x00110000 | uint32_t(e.size()));
        b.insert(b.end(), e.begin(), e.end());
        put32(b, 0x34, there |= 0x40);
        return *this;
    }
    Event &element(uint32_t at, uint32_t flag, const Bytes &e) {
        memcpy(&b[at], e.data(), e.size());
        put32(b, 0x34, there |= flag);
        return *this;
    }
    Announcement a() const { return parseSwitchEvent(b.data(), uint32_t(b.size()), kAp); }
    uint32_t width() const { return announcedWidth(a()); }
};

static Goal go(const Event &e, Link link) { return goal(e.a(), link, opd2515_a80211::bssChanToFreqForBand(e.a().channel, link.mhz)); }
static bool is(const Goal &g, uint32_t mhz, uint32_t width) { return g.what == kGo && g.mhz == mhz && g.widthMhz == width; }

static void testMessages() {
    uint8_t out[kCsaOffloadBytes];
    buildCsaOffload(out, 0, true);
    const uint8_t want[12] = { 8,0,0x92,0, 0,0,0,0, 1,0,0,0 };
    assert(kWmiCmdCsaOffload == 0x1a001 && kWmiEvtCsaHandling == 0x1a001 && memcmp(out, want, 12) == 0);
    buildCsaOffload(out, 3, false);
    assert(out[0] == 8 && out[2] == 0x92 && out[4] == 3 && out[8] == 0);   // WMI_CSA_OFFLOAD_DISABLE
    memset(out, 0xee, sizeof(out));
    buildCsaReject(out, 0);
    const uint8_t no[12] = { 8,0,0xb6,0x04, 0,0,0,0, 0,0,0,0 };            // wmi_csa_event_status_ind_fixed_param, "accept: 1 reject : 0"
    assert(kWmiCmdCsaStatus == 0x5036 && kCsaStatusBytes == 12 && memcmp(out, no, 12) == 0);

    // four services in a word: number 20 is bit 0 of the sixth word
    Bytes words(128, 0);
    assert(!firmwareCounts(words.data(), 128));
    words[20] = 1;
    assert(firmwareCounts(words.data(), 128) && firmwareCounts(words.data(), 24) && !firmwareCounts(words.data(), 20) && !firmwareCounts(nullptr, 128));
    memset(words.data(), 0xff, 128);
    words[20] = 0xfe;
    assert(!firmwareCounts(words.data(), 128));
}

static void testAnnouncements() {
    assert(Event().old(149).a().present && Event().old(149).a().channel == 149 && Event().old(149).a().opClass == 0);
    const Announcement both = Event().old(149).extended(128, 157).a();
    assert(both.channel == 157 && both.opClass == 128);                   // the extended one is more exact
    assert(!Event().a().present && !Event().wide(1, 42, 0).a().present);
    Event other = Event().old(36);
    other.b[0x15] ^= 1;
    assert(!other.a().present && !other.a().ours && Event().a().ours);     // of another access point
    Event silent = Event().old(36).wide(1, 42, 0);
    put32(silent.b, 0x34, 1);                                             // there are bytes, but the firmware does not vouch for them
    assert(silent.a().present && !silent.a().wide && silent.width() == 40);
    put32(silent.b, 0x34, 0);
    assert(!silent.a().present);
    Event half = Event().old(149).extended(128, 157);
    put32(half.b, 0x34, 1);
    assert(half.a().channel == 149 && half.a().opClass == 0);             // the same for the extended one
    for (uint8_t n : { 2, 4, 5 }) assert(!Event().element(0x18, 1, { 37, n, 1, 149, 1 }).a().present);   // element 37 has three bytes
}

static void testWidths() {
    // hostapd's announcement of 80 MHz: element 37, 60 with class 128, wrapper with 194
    assert(Event().old(149).extended(128, 149).wrapper({ 194, 3, 1, 155, 0 }).width() == 80);
    assert(Event().old(149).width() == 40);                               // nothing said
    assert(Event().old(36).wide(0, 38, 0).width() == 40);
    assert(Event().extended(128, 36).wide(0, 38, 0).width() == 40);       // the element is more exact than the class
    assert(Event().old(36).wide(1, 42, 0).width() == 80);
    assert(Event().old(36).wide(1, 42, 50).width() == 160);
    assert(Event().old(64).wide(1, 58, 50).width() == 160);               // the main half may be the upper one
    assert(Event().old(36).wide(1, 42, 155).width() == 80);               // two halves apart
    assert(Event().old(36).wide(2, 50, 0).width() == 160);                // the older way to say it
    assert(Event().old(36).wide(3, 42, 155).width() == 80);
    assert(Event().old(36).wide(1, 155, 0).width() == 40);                // the middle of another channel
    assert(Event().old(36).wide(2, 114, 0).width() == 40);
    assert(Event().old(36).wide(1, 0, 0).width() == 40);
    assert(Event().extended(129, 36).wide(1, 155, 0).width() == 160);     // then the class counts
    assert(Event().old(36).wide(1, 40, 0).width() == 40);                 // 40 is no middle for 80 around 36
    // the element of its own comes first, then the long wrapper, then the short one
    assert(Event().old(36).wide(1, 42, 0).longWrapper({ 194, 3, 1, 42, 50 }).width() == 80);
    assert(Event().old(36).wrapper({ 194, 3, 1, 42, 0 }).longWrapper({ 194, 3, 1, 42, 50 }).width() == 160);
    assert(Event().old(36).longWrapper({ 7, 6, 67, 78, 32, 36, 8, 23, 194, 3, 1, 42, 50 }).width() == 160);   // behind the country
    assert(Event().old(36).wrapper({ 195, 2, 0, 40, 194, 3, 1, 42, 0 }).width() == 80);
    assert(Event().old(36).wrapper({ 195, 2, 0, 40 }).width() == 40);
    assert(Event().old(36).wrapper({ 195, 9, 0, 40, 194, 3, 1, 42, 0 }).width() == 40);   // a wrong length: nothing behind it counts
    assert(Event().old(36).wrapper({ 196, 5, 194, 3, 1, 42, 0 }).width() == 40);          // a wrapper in a wrapper is none
    Event tail = Event().old(36).wrapper({ 194, 3, 1, 42 });                              // it ends inside; what lies behind it is not its own
    assert(tail.b[0x3c + 6] == 0 && !tail.a().wide && tail.width() == 40);
    assert(Event().old(6).wide(1, 8, 0).width() == 80);                                   // 0 is no second middle, also when it is 8 apart from the first

    // table E-4
    const struct { uint8_t cls; uint32_t width; uint8_t band; } table[] = {
        {81,20,2},{82,20,2},{83,40,2},{84,40,2},{115,20,5},{116,40,5},{117,40,5},{118,20,5},{119,40,5},{120,40,5},{121,20,5},{122,40,5},{123,40,5},
        {124,20,5},{125,20,5},{126,40,5},{127,40,5},{128,80,5},{129,160,5},{130,80,5},
    };
    for (const auto &t : table) assert(opClass(t.cls).widthMhz == t.width && opClass(t.cls).band == t.band);
    for (uint32_t c = 131; c <= 137; ++c) assert(opClass(uint8_t(c)).band == 6);
    for (uint32_t c : { 0u, 1u, 5u, 80u, 85u, 114u, 138u, 180u, 255u }) assert(opClass(uint8_t(c)).widthMhz == 0 && opClass(uint8_t(c)).band == 0);

    // 40 MHz channels of 5 GHz: the pairs and their middles, table E-4 (116/117 ... 126/127)
    const uint8_t middles[][3] = { {36,40,38},{44,48,46},{52,56,54},{60,64,62},{100,104,102},{108,112,110},{116,120,118},{124,128,126},{132,136,134},
                                   {140,144,142},{149,153,151},{157,161,159} };
    for (const auto &m : middles) for (int i = 0; i < 2; ++i) assert(centre40(5000 + 5 * m[i]) == 5000u + 5 * m[2]);
    for (uint32_t mhz : { 2412u, 2437u, 2484u, 5160u, 5340u, 5480u, 5740u, 5825u }) assert(centre40(mhz) == 0);
}

static void testBrokenEvents() {
    for (const Event &full : { Event().old(36).extended(129, 36).wide(1, 42, 50), Event().old(36).longWrapper({ 194, 3, 1, 42, 50 }),
                               Event().old(36).wrapper({ 194, 3, 1, 42, 50 }) }) {
        assert(full.a().wide);
        for (uint32_t n = 0; n <= full.b.size(); ++n) {   // cut off anywhere; the sanitizer looks for reads behind the end
            const Bytes cut(full.b.begin(), full.b.begin() + n);
            (void)parseSwitchEvent(cut.data(), n, kAp);
        }
    }
    assert(!parseSwitchEvent(nullptr, 100, kAp).present);
    Event lies = Event().old(36).longWrapper({ 194, 3, 1, 42, 50 });
    put32(lies.b, 0x6c, 0x00110000 | 200);
    assert(lies.a().present && !lies.a().wide);
    put32(lies.b, 0x6c, 0x00120008);
    assert(!lies.a().wide);
    for (uint32_t v = 0; v < 65536; ++v) {          // elements of any length
        const Bytes e = { 196, uint8_t(v), uint8_t(v >> 8), 2, 194, 3, 1, 42 };
        Announcement a = {};
        readElements(e.data(), uint32_t(e.size()), a);
    }
}

static void testWhereTo() {
    const Link at160 = { 5180, 160 };
    assert(is(go(Event().old(149).wide(1, 155, 0), at160), 5745, 80));
    assert(is(go(Event().old(100).wide(1, 106, 114), at160), 5500, 160));
    assert(is(go(Event().old(149), at160), 5745, 40));
    assert(is(go(Event().old(165).wide(1, 155, 0), at160), 5825, 20));            // no wider channel there
    assert(is(go(Event().old(140).wide(2, 138, 0), at160), 5700, 80));            // no 160 MHz there
    assert(is(go(Event().old(100).wide(1, 106, 114), { 5745, 80 }), 5500, 80));   // never wider than the association says
    assert(is(go(Event().old(100).wide(1, 106, 114), { 5745, 20 }), 5500, 20));
    assert(is(go(Event().old(36).wide(1, 42, 50), { 5745, 160 }), 5180, 160));    // back to what it was at first
    // The channel that it is on: nothing changes, whatever width is announced or left out
    for (const Event &e : { Event().old(36), Event().old(36).wide(0, 38, 0), Event().old(36).wide(1, 42, 0), Event().old(36).wide(1, 42, 50), Event().extended(115, 36),
                            Event().extended(128, 36), Event().extended(129, 36) })
        for (uint32_t join : { 20u, 40u, 80u, 160u }) assert(go(e, { 5180, join }).what == kStay);
    assert(go(Event().extended(131, 36), at160).what == kLeave);                  // that one is in 6 GHz
    assert(is(go(Event().old(11), { 2412, 20 }), 2462, 20));
    assert(is(go(Event().extended(83, 11), { 2412, 20 }), 2462, 20));
    assert(go(Event().old(1), { 2412, 20 }).what == kStay);
    assert(is(go(Event().extended(3, 149), at160), 5745, 40));                    // a class that needs a country: the channel is enough

    assert(go(Event().extended(115, 36), { 2412, 20 }).what == kLeave);       // another band
    assert(go(Event().extended(81, 6), at160).what == kLeave);
    assert(go(Event().extended(131, 37), at160).what == kLeave);
    assert(go(Event().extended(133, 149), at160).what == kLeave);                 // there is a channel 149 in 5 GHz, too: not that one
    assert(go(Event().extended(133, 149), { 5745, 80 }).what == kLeave);
    assert(goal(Event().extended(131, 37).a(), { 5955, 20 }, 6135).what == kGo);      // within 6 GHz the class is no reason
    assert(go(Event().old(6), at160).what == kLeave);
    assert(go(Event().old(37), at160).what == kLeave);                            // no such channel
    assert(go(Event().old(0), at160).what == kStay && go(Event(), at160).what == kStay);   // says nothing, ends nothing
}

static void testBelievable() {
    // frame control: beacon 0x0080, action 0x00d0, action without answer 0x00e0, protected 0x4000 (IEEE 802.11-2020 9.2.4.1)
    const struct { uint32_t control; bool open, pmf; } rows[] = {
        { 0x0080, true, true }, { 0x00d0, true, false }, { 0x00e0, true, false }, { 0x40d0, true, true }, { 0x123440d0, true, true }, { 0x40000000 | 0xd0, true, false },
    };
    for (const auto &r : rows) {
        Event e;
        put32(e.b, 4, r.control);
        assert(believable(e.b.data(), uint32_t(e.b.size()), false) == r.open && believable(e.b.data(), uint32_t(e.b.size()), true) == r.pmf);
    }
    assert(!believable(nullptr, 100, false) && !believable(Event().b.data(), 7, false));
}

static void testCommands() {
    // MODE_11NA_HT20 4, NG_HT20 5, AC_VHT20/40/80 8/9/10, AX_HE20/40/80/160 16/17/18/20, HE20_2G 21; WMI_CHAN_WIDTH_20/40/80/160 0/1/2/3
    const uint32_t widths[] = { 20, 40, 80, 160 };
    const uint32_t vht[] = { 8, 9, 10 }, he[] = { 16, 17, 18, 20 };
    for (uint32_t i = 0; i < 4; ++i) {
        assert(phyMode(kHe, 5180, widths[i]) == he[i] && peerWidth(widths[i]) == i);
        if (i < 3) assert(phyMode(kVht, 5180, widths[i]) == vht[i]);
    }
    assert(phyMode(kHt, 5180, 20) == 4 && phyMode(kHt, 2412, 20) == 5 && phyMode(kHe, 2412, 20) == 21);
    assert(kPeerParamWidth == 4 && kPeerParamPhyMode == 13);   // WMI_PEER_CHWIDTH, WMI_PEER_PHYMODE

    const uint8_t ssid[] = { 'h', 'o', 'm', 'e' };
    const struct { uint32_t mhz, width, mode, mid, mid160; } rows[] = {
        { 5500, 160, 20, 5530, 5570 }, { 5500, 80, 18, 5530, 0 }, { 5745, 80, 18, 5775, 0 }, { 5765, 40, 17, 5755, 0 }, { 5825, 20, 16, 5825, 0 },
    };
    for (const auto &r : rows) {
        Bytes b(0xc0, 0xee);
        buildRestart(b.data(), { kGo, r.mhz, r.width }, kHe, ssid, 4, 100, 0x3ff4u);
        assert(kRestartBytes == 172 && get32(b, 0) == 0x00580088 && get32(b, 4) == 0 && get32(b, 0x0c) == 100);
        assert(get32(b, 0x14) == 8);                          // no bit 1: the stock driver sets it for a start only
        assert(get32(b, 0x18) == 4 && memcmp(&b[0x1c], ssid, 4) == 0 && get32(b, 0x54) == 0x3ff4);
        assert(get32(b, 0x8c) == 0x00500018 && get32(b, 0x90) == r.mhz && get32(b, 0x94) == r.mid && get32(b, 0x98) == r.mid160);
        assert((get32(b, 0x9c) & 0x3f) == r.mode);
        assert(get32(b, 0xa8) == 0x00120000);                 // the last four bytes that are sent: an empty array
    }
}

// ---- The move, with the firmware in between ----
struct Io {
    std::string log;
    bool restartOk = true, upOk = true;
    int  word = 0;
    Follow *again = nullptr;       // another announcement while the first one is being carried out
    bool restart() { log += "restart "; return restartOk; }
    int answer() {
        log += "answer ";
        if (again) again->announced(Event().old(44).a(), kAp, 1);
        return word;
    }
    void peer() { log += "peer "; }
    bool up() { log += "up "; return upOk; }
};

static void testMove() {
    const Announcement a = Event().old(149).wide(1, 155, 0).a();
    Follow f = {};
    assert(f.on == 0);                                           // the default
    f.linkUp(160);
    f.announced(a, kAp, 1);
    assert(!f.take() && f.events == 1 && f.ignored == 1);        // the switch is off: only counted
    f.announced(a, kAp, 1, true);
    assert(!f.take() && f.events == 2 && f.ignored == 2);        // the test command goes the same way
    f.on = 1;
    f.announced({}, kAp, 1);
    assert(!f.take() && f.events == 2 && f.foreign == 1);
    f.announced(a, kAp, 1);
    assert(f.take() && !f.take() && f.a.channel == 149 && f.a.seg0 == 155 && f.joinWidthMhz == 160);

    Io io;
    io.again = &f;
    assert(f.move(io) == kMoved && io.log == "restart answer peer up " && f.outcome[kMoved] == 1);
    assert(f.take() && f.a.channel == 44);                       // it moved on meanwhile: the next step goes there
    io = {};
    io.restartOk = false;
    assert(f.move(io) == kNotSent && io.log == "restart ");
    io = {};
    io.word = -1;
    assert(f.move(io) == kNoAnswer && io.log == "restart answer ");
    io = {};
    io.word = 1;
    assert(f.move(io) == kRefused && io.log == "restart answer ");
    io = {};
    io.upOk = false;
    assert(f.move(io) == kNotUp && io.log == "restart answer peer up ");
    f.announced(a, kAp, 1);
    f.linkUp(80);
    assert(!f.take() && f.joinWidthMhz == 80);                   // that was about the last connection
    f.counts = true;
    f.hasTold(true);
    f.ask = 149;
    f.announced(a, kAp, 1);
    f.linkDown();
    assert(!f.take() && f.counts && !f.told && f.ask == 0);      // the next connection has to be told again, and nothing of this one stays
    f.firmwareStarts();
    assert(!f.counts && f.on == 1);      // the setting stays
}

static void testNobodyThere() {
    Follow f = {}; f.on = 1;
    f.linkUp(80);
    assert(!f.silence(1000000, 0));                              // no move, no watch: a quiet network is not our business
    f.moved(5000);
    assert(!f.silence(5000, 4000) && !f.silence(12999, 5000));   // eight seconds
    assert(f.silence(13000, 5000) && f.silent == 1);             // data from before the move does not count
    assert(!f.silence(5000 + 2 * kHearMs, 0));                   // said once
    f.moved(5000);
    f.heard();                                                   // a beacon there
    assert(!f.silence(100000, 0));
    f.moved(5000);
    assert(!f.silence(5600, 5501) && !f.silence(100000, 0));     // or data
    f.moved(5000);
    assert(!f.silence(5010, 5010) && f.silence(5000 + kHearMs, 5010));   // which had been waiting since before the move: no sign of life
    f.moved(5000);
    f.linkDown();
    assert(!f.silence(100000, 0) && f.silent == 2);
}

// When the firmware is told to count and to stop, WMI_CSA_OFFLOAD_ENABLE and _DISABLE.
static void testTelling() {
    std::string log;
    Follow f = {}; f.on = 1;
    bool sends = true;
    auto tick = [&] {                                            // what the driver does in each turn of its loop while connected
        const bool want = f.wants();
        if (!f.mustTell(want)) return;
        log += want ? "on " : "off ";
        if (sends) f.hasTold(want);
    };
    auto said = [&log](const char *what) { const bool ok = log == what; log.clear(); return ok; };
    f.linkUp(80); tick();
    assert(said(""));                                            // it cannot count
    f.counts = true;
    tick(); tick();
    assert(said("on "));                                         // once
    f.linkDown(); f.linkUp(80); tick(); tick();
    assert(said("on "));                                         // and on each connection
    f.on = 0; tick(); tick();
    assert(said("off "));
    f.linkDown(); f.linkUp(80); tick();
    assert(said(""));                                            // a new connection with the switch off: as without all this
    f.on = 1; tick();
    assert(said("on "));
    f.linkDown(); f.on = 0; f.linkUp(80); tick(); tick();
    assert(said("off "));                                        // switched off between two connections: it may still be counting
    f.on = 1; tick(); f.linkDown(); f.on = 0;
    f.firmwareStarts(); f.counts = true;
    log.clear();
    f.linkUp(80); tick();
    assert(said(""));                                            // a firmware that has started again counts nothing
    f.on = 1; sends = false; tick(); sends = true; tick(); tick();
    assert(said("on on "));                                      // not sent: once more
}

// One announcement by the access point `ap`, carried out if it is believed, and nobody there. true = it has cost the connection.
static bool lose(Follow &f, const Announcement &an, const uint8_t ap[6], uint64_t nowMs) {
    f.linkUp(80);
    f.announced(an, ap, nowMs);
    if (!f.take()) return false;
    f.ledNowhere(ap, nowMs);
    return true;
}

// An access point that announces a move for ever and stays, or somebody who forges its beacons: the connection is lost once in ten minutes,
// whatever channel is announced.
static void testLedNowhere() {
    const Announcement a = Event().old(149).a(), b = Event().old(153).a(), low = Event().old(11).a(), low2 = Event().extended(81, 6).a();
    const uint64_t kTenMinutes = 600000;
    Follow f = {}; f.on = 1;
    assert(lose(f, a, kAp, 9000));
    f.firmwareStarts();                                          // neither a new connection nor a new firmware makes it true
    uint32_t n = 0;
    for (uint64_t t = 9001; t < 9000 + kTenMinutes; t += 9999, ++n) assert(!lose(f, n % 2 ? a : b, kAp, t));   // channels by turns
    for (const Announcement *x : { &low, &low2 }) assert(!lose(f, *x, kAp, 20000));                            // channel numbers of another band
    assert(f.doubted == n + 2 && n > 50);
    assert(!lose(f, a, kAp, 9000 + kTenMinutes - 1) && lose(f, a, kAp, 9000 + kTenMinutes));
    assert(!lose(f, b, kAp, 9000 + kTenMinutes + 1));            // from the start again

    Follow g = {}; g.on = 1;
    assert(lose(g, low, kAp, 1) && !lose(g, low2, kAp, 2) && !lose(g, a, kAp, 3));   // also when it began with another band
    g.linkUp(80);
    g.announced(a, kOther, 4);                                   // another access point has said nothing wrong
    assert(g.take() && g.a.channel == 149);
    g.ledNowhere(kOther, 4);
    for (uint64_t t = 5; t < 20; ++t) assert(!lose(g, a, t % 2 ? kAp : kOther, t));   // two of one network by turns

    // Room for four; the fifth takes the place of the oldest. The same one again takes its own.
    Follow h = {}; h.on = 1;
    uint8_t ap[5][6];
    for (int i = 0; i < 5; ++i) { memcpy(ap[i], kAp, 6); ap[i][5] = uint8_t(i); }
    for (int i = 0; i < 4; ++i) h.ledNowhere(ap[i], 100 + i);
    h.ledNowhere(ap[2], 200);
    for (int i = 0; i < 4; ++i) assert(h.disbelieved(ap[i], 300));
    h.ledNowhere(ap[4], 201);
    assert(!h.disbelieved(ap[0], 300) && h.disbelieved(ap[1], 300) && h.disbelieved(ap[2], 300) && h.disbelieved(ap[3], 300) && h.disbelieved(ap[4], 300));
    h.forgetDoubts();
    for (const auto &x : ap) assert(!h.disbelieved(x, 300));
}

// The firmware hears "no" when nothing comes of its event, and only then.
static void testSayNo() {
    const Announcement a = Event().old(149).a();
    Follow f = {}; f.on = 1;
    f.linkUp(80);
    f.announced(a, kAp, 1);
    assert(!f.sayNo && f.take());                                // believed: not yet decided
    f.nothing();                                                 // stays or leaves
    assert(f.sayNo);
    f.linkDown();
    assert(!f.sayNo);
    f.announced({}, kAp, 1);
    assert(!f.sayNo);                                            // not about our connection
    Announcement weak = a;
    weak.present = false;                                        // not protected as it should be
    f.announced(weak, kAp, 1);
    assert(f.sayNo && f.foreign == 2);
    f.linkDown();
    f.ledNowhere(kAp, 1);
    f.announced(a, kAp, 2);
    assert(f.sayNo && f.doubted == 1);
    f.linkDown();
    f.on = 0;
    f.announced(a, kAp, 2);
    assert(f.sayNo && f.ignored == 1);
    f.linkDown();
    f.announced(a, kAp, 2, true);                                // the test command: the firmware has not asked
    f.nothing();
    assert(!f.sayNo && f.ignored == 2);
}

int main() {
    testMessages();
    testAnnouncements();
    testWidths();
    testBrokenEvents();
    testWhereTo();
    testBelievable();
    testCommands();
    testMove();
    testNobodyThere();
    testTelling();
    testLedNowhere();
    testSayNo();
    puts("PASS: wifi_follow_host_test (announcements, new channel and width, the commands, the order of the move, nobody there)");
    return 0;
}
