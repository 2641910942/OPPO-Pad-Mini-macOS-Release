// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Hidden pictures given on their own (VtHidden.h): which samples show nothing, and that the request put behind them names the right one.
// Expected values: for AV1 the headers of a real stream (our test clip, SVT-AV1), in which the encoder's own show_existing_frame says later which
// slot each hidden picture is in; and headers written here field by field from the AV1 (5.5, 5.9.2) and VP9 (6.2, 7.2, Annex B) specifications.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "../board/opd2515/package/qcom_iris/kernel/VtHidden.h"

using namespace vthidden;
using Bytes = std::vector<uint8_t>;

static Bytes hex(const char *text) {
    Bytes b;
    for (; *text; text += 2) { unsigned v; assert(sscanf(text, "%2x", &v) == 1); b.push_back(uint8_t(v)); }
    return b;
}
struct Writer {   // most significant bit first
    std::string bits;
    Writer &u(uint64_t v, unsigned n) { while (n--) bits += char('0' + (v >> n & 1)); return *this; }
    Bytes done(bool trailing) const {
        std::string s = bits;
        if (trailing) s += '1';
        while (s.size() % 8) s += '0';
        Bytes b(s.size() / 8);
        for (size_t i = 0; i < s.size(); ++i) b[i / 8] = uint8_t(b[i / 8] | (s[i] - '0') << (7 - i % 8));
        return b;
    }
};
static uint64_t bitsOf(const Bytes &b, size_t from, unsigned n) {
    uint64_t v = 0;
    for (; n--; ++from) v = v << 1 | (b.at(from / 8) >> (7 - from % 8) & 1);
    return v;
}
static Bytes obu(unsigned type, const Bytes &body, bool sized = true, int layer = -1) {
    Bytes b = { uint8_t(type << 3 | (layer >= 0 ? 4 : 0) | (sized ? 2 : 0)) };
    if (layer >= 0) b.push_back(uint8_t(layer));
    if (sized) { size_t v = body.size(); do { b.push_back(uint8_t((v & 127) | (v > 127 ? 128 : 0))); v >>= 7; } while (v); }
    b.insert(b.end(), body.begin(), body.end());
    return b;
}
static Bytes operator+(Bytes a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static Plan av1(const Bytes &b, Av1Sequence &s) { return av1Plan(b.data(), uint32_t(b.size()), s); }
static Bytes shown(const Bytes &b, const Plan &plan, bool isAv1) {
    Bytes to(b.size() + MaxExtra, 0xee);
    const uint32_t n = withShow(to.data(), b.data(), uint32_t(b.size()), plan, isAv1);
    assert(n <= to.size());
    to.resize(n);
    return to;
}

static void testRealStream() {
    const Bytes sequence = obu(1, hex("0200004a955dfe1b8d5f3202020208"));
    Av1Sequence s;
    assert(av1(sequence, s).kind == Sample::Shows && s.known && !s.model && !s.frameIds && s.orderHintBits == 7);
    Av1Sequence record;   // the same stream's av1C, whose header the encoder wrote with fewer tools on
    assert(av1(hex("0a0f0200004a955dfe1b805f020202020800"), record).kind == Sample::Shows && record.known && record.orderHintBits == 7);
    // The key frame; the pictures of samples 1, 5 and 9 with the slot in which the stream's own request finds each later (samples 2, 4, 8; 6; 10, 12; the first one's is not in this excerpt).
    assert(av1(sequence + obu(6, hex("100084e08041000030bcf3cfbc00")), s).kind == Sample::Shows);
    const struct { const char *frame; int slot; } rows[] = {
        {"2808020000249d21800000808401", 4}, {"2804840000861d25000000808401", 5}, {"2802880000b29d26400000808401", 6}, {"2806280b85861d26000000808483", 6},
        {"280a280984a69d25800000808483", 6}, {"280c240944249d21c00000808401", 5}, {"2810004000001d0fc1030c186041", -1},
    };
    for (const auto &row : rows)
        for (const bool sized : {true, false}) {
            const Bytes sample = obu(6, hex(row.frame), sized);
            const Plan plan = av1(sample, s);
            assert(plan.kind == Sample::CanShow && plan.showSize == 1 && (plan.show[0] & 0x8f) == 0x88);
            if (row.slot >= 0 && (plan.show[0] >> 4 & 7) != row.slot) {
                fprintf(stderr, "%s: slot %d, not %d\n", row.frame, plan.show[0] >> 4 & 7, row.slot);
                assert(false);
            }
            // The picture's OBU with its size, then exactly what the stream writes for a request of its own (sample 2: 1a 01 e8 without the size).
            assert(shown(sample, plan, true) == obu(6, hex(row.frame)) + obu(3, {plan.show[0]}));
        }
    for (const char *visible : {"3003000001ae3a530000010f8803", "300600186d653a53000001010803", "300e001afd0c3a54000001010803"})
        assert(av1(obu(6, hex(visible)), s).kind == Sample::Shows);
    for (const uint8_t request : {0xe8, 0xd8, 0xc8}) assert(av1(obu(3, {request}), s).kind == Sample::Shows);
    // A whole temporal unit, as AVFoundation gives it: left as it is.
    const Bytes unit = obu(2, {}) + obu(6, hex("2808020000249d21800000808401")) + obu(6, hex("3003000001ae3a530000010f8803"));
    assert(av1(unit, s).kind == Sample::Shows && shown(unit, av1(unit, s), true) == unit);
    // Nothing is known about the stream yet: left alone.
    Av1Sequence none;
    assert(av1(obu(6, hex("2808020000249d21800000808401")), none).kind == Sample::Shows);
}

struct Choice {   // a sequence and a frame of it
    bool timing, equal, model, delay, ids, order, screenChoose, screen, mvChoose;
    unsigned points, idBits, removal, presentation, orderBits;
};
static Bytes writeSequence(const Choice &c, const std::vector<unsigned> &idc, const std::vector<bool> &has) {
    Writer w;
    w.u(0, 3).u(0, 1).u(0, 1).u(c.timing, 1);
    if (c.timing) {
        w.u(1, 32).u(60, 32).u(c.equal, 1);
        if (c.equal) w.u(5, 5);                       // uvlc: 2 zeros, 1, two bits
        w.u(c.model, 1);
        if (c.model) w.u(9, 5).u(1, 32).u(c.removal - 1, 5).u(c.presentation - 1, 5);
    }
    w.u(c.delay, 1).u(c.points - 1, 5);
    for (unsigned i = 0; i < c.points; ++i) {
        w.u(idc[i], 12).u(i % 2 ? 9 : 4, 5);
        if (i % 2) w.u(1, 1);
        if (c.timing && c.model) { w.u(has[i], 1); if (has[i]) w.u(700, 10).u(3, 10).u(1, 1); }
        if (c.delay) { w.u(i % 2, 1); if (i % 2) w.u(9, 4); }
    }
    w.u(10, 4).u(10, 4).u(1919, 11).u(1079, 11).u(c.ids, 1);
    if (c.ids) w.u(c.idBits - 3, 4).u(0, 3);         // delta length - 2; additional length - 1
    w.u(5, 3).u(10, 4).u(c.order, 1);
    if (c.order) w.u(3, 2);
    w.u(c.screenChoose, 1);
    if (!c.screenChoose) w.u(c.screen, 1);
    if (c.screenChoose || c.screen) { w.u(c.mvChoose, 1); if (!c.mvChoose) w.u(1, 1); }
    if (c.order) w.u(c.orderBits - 1, 3);
    return w.u(0x155, 11).done(true);
}

static void testEverySequence() {
    std::mt19937 random(7);
    const auto any = [&](unsigned n) { return unsigned(random() % n); };
    unsigned can = 0, blank = 0, visible = 0;
    for (int round = 0; round < 60000; ++round) {
        Choice c = {any(2) != 0, any(2) != 0, any(2) != 0, any(2) != 0, any(2) != 0, any(2) != 0, any(2) != 0, any(2) != 0, any(2) != 0,
                    1 + any(4), 3 + any(13), 1 + any(32), 1 + any(32), 1 + any(8)};
        const bool model = c.timing && c.model;
        std::vector<unsigned> idc; std::vector<bool> has;
        for (unsigned i = 0; i < c.points; ++i) { idc.push_back(any(3) ? 1u << any(4) | 0x100u << any(3) : 0); has.push_back(any(2) != 0); }
        const unsigned type = any(4), refresh = any(5) ? any(256) : 0, id = any(1u << c.idBits), temporal = any(4), spatial = any(3);
        const bool shows = !any(4), showable = any(4) != 0, resilient = any(2) != 0, screen = any(2) != 0;
        const bool layered = temporal || spatial;
        Writer w;
        w.u(0, 1).u(type, 2).u(shows, 1);
        if (shows && model && !c.equal) w.u(1, c.presentation);
        if (!shows) w.u(showable, 1);
        const bool forced = type == 3 || (type == 0 && shows);
        if (!forced) w.u(resilient, 1);
        w.u(any(2), 1);
        if (c.screenChoose) w.u(screen, 1);
        if (c.screenChoose ? screen : c.screen) { if (c.mvChoose) w.u(any(2), 1); }
        if (c.ids) w.u(id, c.idBits);
        if (type != 3) w.u(any(2), 1);
        if (c.order) w.u(any(1u << c.orderBits), c.orderBits);
        if (type == 1 && !resilient) w.u(any(8), 3);
        if (model) {
            const bool removal = any(2) != 0;
            w.u(removal, 1);
            for (unsigned i = 0; removal && i < c.points; ++i) {
                if (!has[i]) continue;
                if (!idc[i] || ((idc[i] >> temporal & 1) && (idc[i] >> (spatial + 8) & 1))) w.u(any(2) ? 0x55555555 : 0, c.removal);
            }
        }
        if (!forced || (type == 0 && !shows)) w.u(refresh, 8);
        const unsigned refreshed = type == 3 ? 255 : refresh;
        w.u(0x2aaaaaaa, 31).u(any(1 << 16), 16);
        const Bytes sample = obu(1, writeSequence(c, idc, has)) + obu(any(2) ? 6 : 3, w.done(true), any(2) != 0, layered ? int(temporal << 5 | spatial << 3) : -1);
        Av1Sequence s;
        const Plan plan = av1(sample, s);
        assert(s.known);
        if (shows) { assert(plan.kind == Sample::Shows); ++visible; continue; }
        if (type == 0 || !showable || !refreshed) { assert(plan.kind == Sample::Blank); ++blank; continue; }
        assert(plan.kind == Sample::CanShow);
        ++can;
        const Bytes show(plan.show, plan.show + plan.showSize);
        size_t at = 4;
        assert(bitsOf(show, 0, 1) == 1 && (refreshed >> bitsOf(show, 1, 3) & 1));
        if (model && !c.equal) at += c.presentation;
        if (c.ids) { assert(bitsOf(show, at, c.idBits) == id); at += c.idBits; }
        assert(bitsOf(show, at, 1) == 1 && show.size() == at / 8 + 1);   // trailing_one_bit, then zeros to the end of the byte
        for (++at; at < show.size() * 8; ++at) assert(!bitsOf(show, at, 1));
        // The result again: a request is in it now, so it shows a picture.
        Av1Sequence again;
        assert(av1(shown(sample, plan, true), again).kind == Sample::Shows);
    }
    assert(can > 10000 && blank > 10000 && visible > 10000);
}

static Bytes vp9(unsigned profile, bool key, bool shows, bool resilient, bool intra, unsigned refresh, bool rgb = false, unsigned more = 40) {
    Writer w;
    w.u(2, 2).u(profile & 1, 1).u(profile >> 1, 1);
    if (profile == 3) w.u(0, 1);
    w.u(0, 1).u(!key, 1).u(shows, 1).u(resilient, 1);
    if (!key) {
        if (!shows) w.u(intra, 1);
        if (!resilient) w.u(2, 2);
        if (intra && !shows) {
            w.u(0x498342, 24);
            if (profile) {
                if (profile >= 2) w.u(1, 1);
                w.u(rgb ? 7 : 2, 3);
                if (!rgb) w.u(0, 1);
                if (profile & 1) { if (rgb) w.u(0, 1); else w.u(2, 3); }
            }
        }
        w.u(refresh, 8);
    } else {
        w.u(0x498342, 24);
    }
    return w.u(0x1234567, more).done(false);
}
static Bytes superframe(const std::vector<Bytes> &frames, unsigned each) {   // Annex B
    Bytes b, index;
    const uint8_t mark = uint8_t(0xc0 | (each - 1) << 3 | (frames.size() - 1));
    index.push_back(mark);
    for (const Bytes &f : frames) { b = b + f; for (unsigned i = 0; i < each; ++i) index.push_back(uint8_t(f.size() >> (8 * i))); }
    index.push_back(mark);
    return b + index;
}
static Plan plan9(const Bytes &b) { return vp9Plan(b.data(), uint32_t(b.size())); }

static void testVp9() {
    for (unsigned profile = 0; profile < 4; ++profile)
        for (unsigned bits = 0; bits < 16; ++bits)
            for (unsigned refresh : {0u, 1u, 8u, 0x80u, 0x60u}) {
                const bool key = bits & 1, resilient = bits & 2, intra = bits & 4, rgb = bits & 8;
                const Bytes seen = vp9(profile, key, true, resilient, intra, refresh, rgb), hidden = vp9(profile, key, false, resilient, intra, refresh, rgb);
                assert(plan9(seen).kind == Sample::Shows && shown(seen, plan9(seen), false) == seen);
                const Plan plan = plan9(hidden);
                if (!key && !refresh) { assert(plan.kind == Sample::Blank); continue; }
                assert(plan.kind == Sample::CanShow);
                unsigned slot = 0;
                while (!key && !(refresh >> slot & 1)) ++slot;
                Writer w;
                w.u(2, 2).u(profile & 1, 1).u(profile >> 1, 1);
                if (profile == 3) w.u(0, 1);
                const Bytes request = w.u(1, 1).u(slot, 3).done(false);
                assert(shown(hidden, plan, false) == superframe({hidden, request}, 4));
                assert(plan9(superframe({hidden, request}, 4)).kind == Sample::Shows);   // once is enough
                for (unsigned each = 1; each <= 4; ++each) {
                    const Bytes other = vp9(profile, false, false, false, false, 2);
                    const Bytes whole = superframe({other, seen}, each), two = superframe({other, hidden}, each);
                    assert(plan9(whole).kind == Sample::Shows);
                    assert(shown(two, plan9(two), false) == superframe({other, hidden, request}, 4));
                }
            }
    assert(plan9({}).kind == Sample::Shows && plan9({0x00, 1, 2}).kind == Sample::Shows);
    const Bytes hidden = vp9(0, false, false, false, false, 4);
    assert(plan9(superframe(std::vector<Bytes>(8, hidden), 2)).kind == Sample::Blank);   // no room for a ninth
}

static void testBroken() {   // cut off or changed anywhere: the sanitizer looks for reads and writes outside
    std::mt19937 random(11);
    const Bytes sequence = obu(1, hex("0200004a955dfe1b8d5f3202020208"));
    for (const Bytes &good : { sequence + obu(6, hex("2808020000249d21800000808401"), false), sequence + obu(3, hex("2802880000b29d26400000808401")) }) {
        for (size_t n = 0; n <= good.size(); ++n) { Av1Sequence s; const Bytes b(good.begin(), good.begin() + long(n)); (void)shown(b, av1(b, s), true); }
        for (int i = 0; i < 40000; ++i) {
            Bytes b = good;
            for (unsigned k = 0; k < 1 + random() % 3; ++k) b[random() % b.size()] = uint8_t(random());
            Av1Sequence s;
            (void)shown(b, av1(b, s), true);
        }
    }
    const Bytes nine = superframe({vp9(0, false, false, false, false, 4), vp9(0, false, false, true, true, 4)}, 2);
    for (size_t n = 0; n <= nine.size(); ++n) { const Bytes b(nine.begin(), nine.begin() + long(n)); (void)shown(b, plan9(b), false); }
    for (int i = 0; i < 40000; ++i) {
        Bytes b = nine;
        for (unsigned k = 0; k < 1 + random() % 3; ++k) b[random() % b.size()] = uint8_t(random());
        (void)shown(b, plan9(b), false);
    }
}

int main() {
    testRealStream();
    testEverySequence();
    testVp9();
    testBroken();
    puts("vt_hidden_host_test: PASS");
}
