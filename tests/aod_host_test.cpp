// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515AodProto.h: the commands against the stock device tree, the rules, and the order on the link against a model of the
// display controller, its link and the panel that complains about everything a real one would not survive.
#include "../board/opd2515/package/Opd2515AodProto.h"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace opd2515_aod;

static int gFail = 0;
#define CHECK(ok, ...) do { if (!(ok)) { if (++gFail < 40) { std::fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #ok); std::fprintf(stderr, __VA_ARGS__); std::fprintf(stderr, "\n"); } } } while (0)

// ---- The commands ----
using Bytes = std::vector<uint8_t>;
struct Command { uint8_t type; Bytes bytes; bool operator==(const Command &o) const { return type == o.type && bytes == o.bytes; } };
// As the tablet's device tree has them: type, last, channel, ack, wait, two bytes of length, the bytes.
static std::vector<Command> ofTree(const std::vector<uint32_t> &cells, size_t length) {
    Bytes b;
    for (const uint32_t c : cells) for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<uint8_t>(c >> s));
    b.resize(length);
    std::vector<Command> r;
    for (size_t i = 0; i + 7u <= b.size();) {
        const size_t n = static_cast<size_t>(b[i + 5u]) << 8 | b[i + 6u];
        r.push_back({b[i], Bytes(b.begin() + static_cast<ptrdiff_t>(i + 7u), b.begin() + static_cast<ptrdiff_t>(i + 7u + n))});
        i += 7u + n;
    }
    return r;
}
// As the DSI host reads them from memory: a short packet has its bytes in the header, a long one a length there and the bytes behind it.
static std::vector<Command> ofPackets(const opd2515_disp::DsiDmaPkt *pkt, uint32_t count) {
    std::vector<Command> r;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t h = pkt[i].words[0];
        const uint8_t type = static_cast<uint8_t>((h >> 16) & 0x3fu);
        Command c = {type, {}};
        CHECK((h >> 31) == 1u, "every packet is the last of its own transfer");
        if (h & (1u << 30)) {
            const uint32_t n = h & 0xffffu;
            for (uint32_t k = 0; k < n; ++k) c.bytes.push_back(static_cast<uint8_t>(pkt[i].words[1u + k / 4u] >> (8u * (k % 4u))));
            CHECK(pkt[i].byteLen == 4u + (n + 3u) / 4u * 4u, "%u", pkt[i].byteLen);
        } else {
            c.bytes.push_back(static_cast<uint8_t>(h));
            if (type == 0x15u) c.bytes.push_back(static_cast<uint8_t>(h >> 8));
            CHECK(pkt[i].byteLen == 4u, "%u", pkt[i].byteLen);
        }
        r.push_back(c);
    }
    return r;
}
static std::vector<Command> ofBatch(const Batch &b) {
    CHECK(!b.bad, "batch");
    return ofPackets(b.pkt, b.count);
}
static void testCommands() {
    const std::vector<uint32_t> kLp1 = {0x39000040u, 0x000006f0u, 0x55aa5208u, 0x00050000u, 0x40000001u, 0x39150000u, 0x40000002u, 0x6f043900u, 0x00000000u, 0x03510dbbu};
    const std::vector<uint32_t> kLow = {0x39000040u, 0x000006f0u, 0x55aa5208u, 0x00150000u, 0x40000002u, 0x6f043900u, 0x00000000u, 0x03510003u};
    const std::vector<uint32_t> kHigh = {0x39000040u, 0x000006f0u, 0x55aa5208u, 0x00150000u, 0x40000002u, 0x6f043900u, 0x00000000u, 0x03510dbbu};
    const std::vector<uint32_t> kNolp = {0x39000040u, 0x000006f0u, 0x55aa5208u, 0x00050000u, 0x40000001u, 0x38390000u, 0x00000003u, 0x51000000u};
    const std::vector<Command> lp1 = ofTree(kLp1, 40u), low = ofTree(kLow, 32u), high = ofTree(kHigh, 32u), nolp = ofTree(kNolp, 31u);
    CHECK(lp1.size() == 4u && low.size() == 3u && high.size() == 3u && nolp.size() == 3u, "%zu %zu %zu %zu", lp1.size(), low.size(), high.size(), nolp.size());
    CHECK(ofBatch(enterBatch(kBright)) == lp1, "bright");
    CHECK(ofBatch(leaveBatch()) == nolp, "leave");
    // at once at the wanted level: lp1 with the last command of aod-low or aod-high
    CHECK(lp1.back() == high.back(), "high");
    std::vector<Command> dim = lp1;
    dim.back() = low.back();
    CHECK(ofBatch(enterBatch(kDim)) == dim, "dim");
}

static void testRules() {
    CHECK(whyNot({kAlwaysDim, false, false, false, true, 80, false}) == Why::kShown, "good");
    for (uint32_t bits = 0; bits < 32u; ++bits) {
        for (const int32_t percent : {-1, 0, 9, 10, 100}) {
            for (const uint32_t setting : {0u, 1u, 2u, 3u, 4u, 99u}) {
                const Facts f = {setting, (bits & 1u) != 0u, (bits & 2u) != 0u, (bits & 4u) != 0u, (bits & 8u) != 0u, percent, (bits & 16u) != 0u};
                const bool lowBattery = (percent == 0 || percent == 9) && !f.power;
                const bool want = setting >= 1u && setting <= 3u && !f.covered && !f.otherScreen && f.sheet && !lowBattery && !f.rests;
                CHECK((whyNot(f) == Why::kShown) == want, "setting %u bits %u percent %d", setting, bits, percent);
            }
        }
    }
    CHECK(whyNot({kOff, true, false, true, false, 1, true}) == Why::kSetOff, "off comes first");
    CHECK(sizeof(kWhy) / sizeof(kWhy[0]) == static_cast<size_t>(Why::kPanelRefused) + 1u && std::string(kWhy[static_cast<uint32_t>(Why::kHours)]) == "not at this hour" &&
          std::string(kWhy[static_cast<uint32_t>(Why::kPanelRefused)]) == "panel refused", "a word for each");
    // the hours: 07:00 to 23:00, over midnight, all day, nonsense
    const Hours day = {420, 1380}, night = {1320, 360};
    CHECK(!day.shows(419) && day.shows(420) && day.shows(1379) && !day.shows(1380) && !day.shows(0), "day");
    CHECK(night.shows(1320) && night.shows(1439) && night.shows(0) && night.shows(359) && !night.shows(360) && !night.shows(1319), "night");
    CHECK((Hours{0, 0}).shows(700) && (Hours{600, 600}).shows(5) && (Hours{-1, 5}).shows(700) && (Hours{5, 1440}).shows(700), "all day");
    // light: 12 and 50 lux are the limits of the stock sensor file, between them nothing changes
    CHECK(levelOf(kAlwaysDim, 5000, kBright) == kDim && levelOf(kAlwaysBright, 0, kDim) == kBright && levelOf(kOff, 100, kBright) == kNoLevel && levelOf(7u, 1, kDim) == kNoLevel, "fixed");
    CHECK(levelOf(kByLight, -1, kNoLevel) == kDim && levelOf(kByLight, 12, kBright) == kDim && levelOf(kByLight, 50, kDim) == kBright, "ends");
    for (int32_t lux = 13; lux < 50; ++lux) CHECK(levelOf(kByLight, lux, kDim) == kDim && levelOf(kByLight, lux, kBright) == kBright, "%d", lux);
}

// ---- The model ----
// Time runs with every access. While "repeat" is on, a frame begins at every refresh signal of the panel: the pipes' addresses are taken when
// something was flushed, the lanes are busy until the frame is over, then the panel has the picture. The link looks idle for a moment after the frame
// has begun, because the first lines go through the compression first.
struct Machine {
    std::map<uint32_t, uint32_t> regs;
    uint64_t t = 0;
    double periodUs = 1e6 / 120.0, frameUs = 6000.0;
    uint64_t beganAt = 0, lateUs = 400;
    bool countAtEnd = false, sendsAtAll = true;
    int deafWakes = 0;                      // so many exits from the rest are not answered
    uint32_t taken = 0, panel = 0;          // addresses
    uint64_t busyUntil = 0, nextRefresh = 100;
    uint32_t frames = 0, restMask = 0x1fu;
    uint64_t requestAt = 0, exitAt = 0;
    std::vector<std::string> bad;
    void complain(const std::string &s) { bad.push_back(s); }

    void frameOver() {
        if (busyUntil != 0 && t >= busyUntil) { panel = taken; busyUntil = 0; if (countAtEnd) ++frames; }
    }
    void run(uint64_t us) {
        const uint64_t end = t + us;
        while (t < end) {
            uint64_t next = end;
            if (busyUntil != 0 && busyUntil < next) next = busyUntil;
            if (nextRefresh < next) next = nextRefresh;
            t = next > t ? next : t;
            frameOver();
            if (t >= nextRefresh) {
                nextRefresh += static_cast<uint64_t>(periodUs);
                if ((regs[kRepeat] >> 31) != 0u && sendsAtAll && busyUntil == 0) {
                    if (restMask != 0u) complain("a frame into resting lanes");
                    if ((regs[kCtlFlush] & 3u) == 3u) {
                        taken = regs[kPipe[0] + kPipeAddress];
                        if (taken != regs[kPipe[1] + kPipeAddress]) complain("two halves of two pictures");
                        regs[kCtlFlush] = 0;
                    }
                    if (!countAtEnd) ++frames;
                    beganAt = t;
                    busyUntil = t + static_cast<uint64_t>(frameUs);
                }
            }
        }
    }
    bool looksBusy() const { return busyUntil != 0 && t >= beganAt + lateUs; }
    uint32_t rd(uint32_t off) {
        run(1);
        if (off == kDsiStatus) return looksBusy() ? kDsiSending : 0u;
        if (off == kFrames) return frames;
        if (off == kPhy + 0x14cu) return looksBusy() ? 0x10u : 0x1fu;
        if (off == kPhy + 0x148u) {
            if (requestAt != 0 && t - requestAt >= 100u) restMask = 0x1fu;
            return ~restMask & 0x1fu;
        }
        return regs[off];
    }
    void wr(uint32_t off, uint32_t v) {
        run(1);
        const uint32_t was = regs[off];
        regs[off] = off == kCtlFlush ? was | v : v;
        if (off == kPhy + 0x0a4u) {
            if (v == 0x1fu) {
                if (busyUntil != 0) complain("rest asked for while a frame is sent");
                if ((regs[kRepeat] >> 31) != 0u) complain("rest asked for while frames go on");
                requestAt = t;
            } else if (v == 0u) {
                if (exitAt == 0 || t - exitAt < 1000u) complain("the lanes had less than 1 ms to wake");
                else if (deafWakes > 0) --deafWakes;
                else if (regs[kPhy + 0x414u] == 0u) complain("no setting for the clock lane");
                else { restMask = 0u; requestAt = 0; }
            }
        }
        if (off == kPhy + 0x0a8u) exitAt = v == 0x1fu ? t : exitAt;
        if (off == kRepeat && (v >> 31) != 0u && restMask != 0u) complain("frames switched on while the lanes rest");
    }
};
struct ThreadIo {   // like the driver: a poll sleeps for a millisecond or two
    Machine &m;
    uint32_t naps = 0;
    uint32_t rd(uint32_t o) { return m.rd(o); }
    void wr(uint32_t o, uint32_t v) { m.wr(o, v); }
    void us(uint32_t n) { m.run(n); }
    void nap() { m.run(1000u + 700u * (naps++ % 3u)); }
    uint64_t now() { return m.t; }
};

constexpr uint32_t kOurs = 0x94000000u, kTheirs = 0x82000000u, kStride = 6720u, kClock = 0x2au;
static void machineRests(Machine &m) {   // as the shown picture leaves it: lanes at rest, macOS's picture flushed and waiting
    m.regs[kPipe[0] + kPipeAddress] = m.regs[kPipe[1] + kPipeAddress] = kTheirs;
    m.regs[kCtlFlush] = 3u;
    m.regs[kPhy + 0x0a4u] = 0x1fu;
    m.panel = 0x77u;
}
static Renewed renewOn(Machine &m) {
    ThreadIo io{m};
    return renew(io, Picture{kOurs, kStride}, Picture{kTheirs, kStride}, kClock, kFrameLimitUs);
}
static void after(Machine &m, const char *what) {
    for (const std::string &s : m.bad) CHECK(false, "%s: %s", what, s.c_str());
    CHECK((m.regs[kRepeat] >> 31) == 0u, "%s: frames go on", what);
    CHECK(m.regs[kPipe[0] + kPipeAddress] == kTheirs && m.regs[kPipe[1] + kPipeAddress] == kTheirs && m.regs[kCtlFlush] == 3u, "%s: macOS's picture does not wait", what);
    CHECK(m.regs[kPipe[0] + kPipeStride] == kStride && m.regs[kPipe[1] + kPipeStride] == kStride, "%s: stride", what);
    const uint32_t shown = m.panel;
    m.run(500000u);
    CHECK(m.panel == shown && m.bad.empty(), "%s: something was sent afterwards", what);
}
static void testRenew() {
    for (const double hz : {144.0, 120.0, 90.0, 60.0, 30.0, 15.0}) {
        for (const bool atEnd : {false, true}) {
            for (const uint64_t phase : {0u, 1000u, 3300u, 7000u, 16000u}) {
                Machine m;
                machineRests(m);
                m.periodUs = 1e6 / hz;
                m.countAtEnd = atEnd;
                m.nextRefresh = 50u + phase;
                const Renewed r = renewOn(m);
                CHECK(r.sent && r.rest == kLanes, "%.0f Hz: sent %d rest 0x%x", hz, r.sent, r.rest);
                CHECK(m.panel == kOurs, "%.0f Hz: the panel has 0x%x", hz, m.panel);
                CHECK(m.t < 2600u + static_cast<uint64_t>(4.2e6 / hz) + 12000u, "%.0f Hz: took %llu us", hz, static_cast<unsigned long long>(m.t));
                after(m, "renewed");
            }
        }
    }
    {   // the panel gives no refresh signal in this mode: said so, and the lanes rest again
        Machine m;
        machineRests(m);
        m.sendsAtAll = false;
        const Renewed r = renewOn(m);
        CHECK(!r.sent && r.rest == kLanes && m.panel == 0x77u, "sent %d rest 0x%x", r.sent, r.rest);
        CHECK(m.t < kFrameLimitUs + 10000u, "%llu", static_cast<unsigned long long>(m.t));
        after(m, "no signal");
    }
    for (uint64_t at = 199000u; at < 204000u; at += 250u) {   // one refresh a second: too slow to wait for, but a frame may begin just at the end
        Machine m;
        machineRests(m);
        m.periodUs = 1e6;
        m.nextRefresh = at;
        const Renewed r = renewOn(m);
        CHECK(!r.sent && r.rest == kLanes, "at %llu: rest 0x%x", static_cast<unsigned long long>(at), r.rest);
        after(m, "a late frame");
    }
    {   // a frame that does not end: the lanes are not put to rest under it
        Machine m;
        machineRests(m);
        m.frameUs = 1e9;
        const Renewed r = renewOn(m);
        CHECK(!r.sent && r.rest == 0u, "rest 0x%x", r.rest);
        for (const std::string &s : m.bad) CHECK(false, "%s", s.c_str());
    }
    for (const int deaf : {1, 2}) {   // the lanes wake at the second try, or not at all
        Machine m;
        machineRests(m);
        m.deafWakes = deaf;
        const Renewed r = renewOn(m);
        CHECK(r.sent == (deaf == 1) && r.rest == kLanes && m.panel == (deaf == 1 ? kOurs : 0x77u), "deaf %d: sent %d", deaf, r.sent);
        after(m, "deaf lanes");
    }
}
static void testFirstPicture() {   // the way in: macOS's pictures flow at 120 Hz, then ours is the last one
    for (const uint64_t phase : {0u, 2000u, 5000u, 8000u}) {
        Machine m;
        m.restMask = 0u;
        m.regs[kRepeat] = kEveryRefresh;
        m.regs[kPipe[0] + kPipeAddress] = m.regs[kPipe[1] + kPipeAddress] = kTheirs;
        m.regs[kCtlFlush] = 3u;
        m.nextRefresh = 10u + phase;
        m.run(40000u + phase);
        CHECK(m.panel == kTheirs, "0x%x", m.panel);
        ThreadIo io{m};
        CHECK(sendPicture(io, Picture{kOurs, kStride}, kFrameLimitUs), "phase %llu", static_cast<unsigned long long>(phase));
        CHECK(m.panel == kOurs && m.busyUntil == 0, "0x%x", m.panel);
        CHECK(lanesRest(io) == kLanes, "rest");
        point(io, Picture{kTheirs, kStride});
        after(m, "first picture");
    }
}

// The panel must not stay in the low power mode because one message was lost.
static void testLeaving() {
    Leave l = {};
    int sent = 0, lost = 0;
    const auto send = [&]() { ++sent; return sent > lost; };
    CHECK(l.late(send) && sent == 0, "nothing owed, nothing sent");
    lost = 1;
    CHECK(l.now(send) && sent == 2 && !l.owed, "one lost message: sent again at once");
    sent = 0; lost = 3;
    CHECK(!l.now(send) && sent == 3 && l.owed, "three lost: it gives up and remembers");
    CHECK(l.late(send) && sent == 4 && !l.owed, "the next one who switches the panel on sends it");
    CHECK(l.late(send) && sent == 4, "and only once");
    CHECK(isDark(true, 7u) && isDark(true, 2u) && isDark(true, 4u), "display off or sleep arrived");
    CHECK(!isDark(true, 1u) && !isDark(true, 0u) && !isDark(false, 7u), "still lit: only the brightness arrived, nothing did, or the lanes never woke");
}

// Trouble in the middle of a sleep.
static void testTrouble() {
    for (uint32_t bits = 0; bits < 16u; ++bits) {
        const bool shown = (bits & 1u) != 0u, wanted = (bits & 2u) != 0u, drawn = (bits & 4u) != 0u, usable = (bits & 8u) != 0u;
        const Night n = nightOf(shown, wanted, drawn, usable);
        CHECK((n == Night::kNothing) == (!shown || wanted) && (n == Night::kDraw) == (shown && !wanted && drawn && usable), "%u", bits);
    }
    CHECK(nightOf(true, false, true, false) == Night::kEnd && nightOf(true, false, false, true) == Night::kEnd, "a clock that would stand ends the sleep");
    // A frame that never ends: the lanes are left awake. The wake puts the stored registers back, in which they rest; without that they stay awake.
    Machine m;
    machineRests(m);
    m.frameUs = 1e9;
    const Renewed r = renewOn(m);
    CHECK(!r.sent && r.rest == 0u, "the frame hangs");
    CHECK(restAfter(true, r.rest) == kLanes && restAfter(false, r.rest) == 0u && restAfter(false, 0x0fu) == 0x0fu, "what the lanes do then");
}

// A night: the processor looks up every ten seconds and when its timer says so. Every minute has to be drawn once, at its beginning.
static void testNight() {
    constexpr uint64_t kSecond = 19200000u;
    const int64_t start = 1798239570250LL;   // 2026-12-25 22:59:30.250 UTC
    Minutes m = {0, 0u, kNever};
    CHECK(!m.due(~0ULL >> 1) && !m.due(~0ULL), "nothing was begun");
    const uint64_t boot = 123456789u;
    m.begin(start, boot);
    CHECK(m.next == boot + 571200000u, "%llu", static_cast<unsigned long long>(m.next - boot));   // 29.75 s
    CHECK(!m.due(boot + 29 * kSecond) && m.due(m.next), "due");
    CHECK(m.due(m.next - kSecond / 4u) && !m.due(m.next - kSecond / 2u), "a quarter of a second early serves, half a second does not");
    for (const uint64_t poll : {10 * kSecond, 100 * kSecond / 1000u, 7 * kSecond + 12345u, 3600 * kSecond}) {
        Minutes n = {0, 0u, kNever};
        n.begin(start, boot);
        int64_t want = 1798239600;   // 23:00:00
        uint64_t now = boot, look = boot + poll;
        uint32_t drawn = 0u, waits = 0u;
        while (drawn < 600u) {
            now = n.next < look ? n.next : look;   // the wait ends at the earlier of the two
            ++waits;
            if (now == look) look = now + poll;
            if (n.due(now)) {
                const double exact = static_cast<double>(start) + static_cast<double>(now - boot) / 19200.0;   // ms
                const int64_t have = n.take(now);
                CHECK(have == want, "minute %u: %lld", drawn, static_cast<long long>(have - want));
                CHECK(exact >= static_cast<double>(want) * 1000 - 300.001 && exact < static_cast<double>(want) * 1000 + 1.001, "minute %u at %f", drawn, exact - static_cast<double>(want) * 1000);
                CHECK(!n.due(now), "minute %u twice", drawn);
                want += 60;
                ++drawn;
            }
            now += kSecond / 20u;   // what one picture takes
        }
        CHECK(waits <= drawn + (now - boot) / poll + 1u, "%u waits", waits);
        if (gFail) return;
    }
    Minutes late = {0, 0u, kNever};   // kept from it for three minutes and a half: the minute that is, not the one that was
    late.begin(start, boot);
    CHECK(late.take(boot + 240 * kSecond) == 1798239780, "late");   // 23:03:30.25
    CHECK(late.next == boot + 240 * kSecond + 571200000u, "after it");
}

int main() {
    testCommands();
    testRules();
    testRenew();
    testFirstPicture();
    testLeaving();
    testTrouble();
    testNight();
    if (gFail) { std::fprintf(stderr, "aod_host_test: %d failure(s)\n", gFail); return 1; }
    std::printf("aod_host_test: ALL PASSED (commands of the device tree, rules, 60 renewals at 15 to 144 Hz, five kinds of trouble, first picture, a lost way out, four nights of 600 minutes)\n");
    return 0;
}
