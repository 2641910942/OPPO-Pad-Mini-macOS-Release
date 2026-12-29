// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test (ASan+UBSan) of the always-on display's clock made of ready pieces: opd-face.h builds a sheet as opd-tuned does on the tablet,
// Opd2515AodFace.h checks it and puts the picture together as the driver does. The font of this test writes every character as a box with the
// character's code in seven fields, so the picture can be read back from the panel's memory. How a turned picture lies there comes from the touch
// driver (physToLogicalPx), the calendar from the C library.
#include "../board/opd2515/package/Opd2515AodFace.h"
#include "../board/opd2515/package/Opd2515TouchGesture.h"
#include "../tools/tablet/opd-tuned/opd-clock.h"
#include "../tools/tablet/opd-tuned/opd-face.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

using namespace opd2515_aod;

static int gFail = 0;
#define CHECK(ok, ...) do { if (!(ok)) { if (++gFail < 40) { std::fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #ok); std::fprintf(stderr, __VA_ARGS__); std::fprintf(stderr, "\n"); } } } while (0)

// The two headers describe the same bytes.
#define SAME(A, a, B, b) static_assert(offsetof(A, a) == offsetof(B, b) && sizeof(A::a) == sizeof(B::b), #a)
SAME(Cut, at, OpdCut, at); SAME(Cut, w, OpdCut, w); SAME(Cut, h, OpdCut, h); SAME(Cut, left, OpdCut, left); SAME(Cut, top, OpdCut, top); SAME(Cut, advance, OpdCut, advance);
SAME(Spot, x, OpdSpot, x); SAME(Spot, y, OpdSpot, y); SAME(Spot, align, OpdSpot, align); SAME(Spot, level, OpdSpot, level);
SAME(Plan, rows, OpdPlan, rows); SAME(Plan, below, OpdPlan, below); SAME(Plan, track, OpdPlan, track); SAME(Plan, kern, OpdPlan, kern); SAME(Plan, hours, OpdPlan, hours);
SAME(Plan, minutes, OpdPlan, minutes); SAME(Plan, date, OpdPlan, date); SAME(Plan, battery, OpdPlan, battery); SAME(Plan, cuts, OpdPlan, cuts);
SAME(Sheet, magic, OpdSheet, magic); SAME(Sheet, version, OpdSheet, version); SAME(Sheet, size, OpdSheet, size); SAME(Sheet, days, OpdSheet, days);
SAME(Sheet, firstDay, OpdSheet, firstDay); SAME(Sheet, offset, OpdSheet, offset); SAME(Sheet, after, OpdSheet, after); SAME(Sheet, h24, OpdSheet, h24);
SAME(Sheet, change, OpdSheet, change); SAME(Sheet, plans, OpdSheet, plans);
static_assert(sizeof(Sheet) == sizeof(OpdSheet) && sizeof(Cut) == sizeof(OpdCut) && sizeof(Spot) == sizeof(OpdSpot) && kSheetMagic == OPD_SHEET_MAGIC && kSheetMost == OPD_SHEET_MOST, "");
static_assert(int(kColon) == kOpdColon && int(kSmall0) == kOpdSmall && int(kPercent) == kOpdPercent && int(kBoltCut) == kOpdBolt && int(kShell) == kOpdShell && int(kFill) == kOpdFill &&
              int(kDate0) == kOpdDate && int(kCuts) == kOpdCuts, "");

constexpr int kW = kGlassW, kH = kGlassH;
static std::vector<uint32_t> gMemory(static_cast<size_t>(kW) * kH, kBlack);
static Canvas gCanvas = {gMemory.data(), kW, kW, kH, 0u, {0, 0, 0, 0}};

// ---- The font of the test: boxes .5 by .7 of the size, .6 from one to the next ----
constexpr double kStep = .6, kPair14 = -.05;   // 1 and 4 stand closer
static double fontWidth(void *, OpdFont, double size, const char *text) {
    double w = kStep * size * static_cast<double>(std::strlen(text));
    for (const char *p = text; *p; ++p) if (p[0] == '1' && p[1] == '4') w += kPair14 * size;
    return w;
}
static int fontInk(void *, OpdFont font, double size, const char *text, int part, OpdInk *o) {
    const std::string s = part < 0 ? text : std::string(1, text[part]);
    const int w = static_cast<int>(size / 2), h = static_cast<int>(size * .7), step = static_cast<int>(lround(size * kStep)), n = static_cast<int>(s.size());
    o->w = step * (n - 1) + w;
    o->h = h;
    o->left = 1;
    o->top = -h - (part >= 0 ? static_cast<int>(size / 20) : 0);   // what stands between others is a little higher
    o->advance = kStep * size * n;
    o->px = static_cast<uint8_t *>(std::calloc(static_cast<size_t>(o->w), static_cast<size_t>(h)));
    for (int i = 0; i < n; ++i) for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const int cx = (x - 2) * 2 / (w - 4), cy = (y - 2) * 4 / (h - 4), bit = cy * 2 + cx;
        const bool edge = x < 2 || y < 2 || x >= w - 2 || y >= h - 2;
        o->px[y * o->w + i * step + x] = edge || (bit < 7 && (s[static_cast<size_t>(i)] >> bit & 1)) ? 255 : (x + y + font) % 9 == 0 ? 20 : 0;
    }
    return 0;
}
static int fontDay(void *, int style, long day, char *text, size_t size) { std::snprintf(text, size, "%c%ld", style == 1 ? 'L' : 's', day); return 0; }
static const OpdDraw kDraw = {nullptr, fontInk, fontWidth, fontDay};

struct Free { OpdSheet *p; ~Free() { std::free(p); } };
// In a buffer of exactly its size, so that every byte beyond is noticed.
static std::vector<uint32_t> sheet(int style, long first, int days, OpdZone zone = {0, 0, 0}, int h24 = 1) {
    const Free s = {opdSheet(&kDraw, style, zone, h24, first, days)};
    CHECK(s.p, "style %d", style);
    if (!s.p) std::exit(1);
    std::vector<uint32_t> v((s.p->size + 3u) / 4u);
    std::memcpy(v.data(), s.p, s.p->size);
    return v;
}
static size_t sizeOf(const std::vector<uint32_t> &v) { return reinterpret_cast<const Sheet *>(v.data())->size; }

// ---- The reader ----
struct Image {
    int w = 0, h = 0, x0 = 0, x1 = 0, y0 = 0, y1 = 0;   // the screen, and the part of it with a picture
    std::vector<uint8_t> px;
    uint8_t at(int x, int y) const { return px[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)]; }
    bool ink(int x, int y) const { return at(x, y) > 100; }
};
static Image seen(uint32_t rot) {   // the whole screen, as somebody sees it who holds the tablet turned by `rot`
    Image m;
    m.w = (rot & 1u) ? kH : kW;
    m.h = (rot & 1u) ? kW : kH;
    m.px.assign(static_cast<size_t>(kW) * kH, 0);
    m.x0 = m.w;
    m.y0 = m.h;
    const Box b = gCanvas.dirty;   // testMoves() looks at the rest
    for (int y = b.y0; y < b.y1; ++y) for (int x = b.x0; x < b.x1; ++x) {
        const uint32_t v = gMemory[static_cast<size_t>(y) * kW + static_cast<size_t>(x)];
        if (v == kBlack) continue;
        int32_t lx = 0, ly = 0;
        opd2515_touch::physToLogicalPx(x, y, static_cast<uint8_t>(rot), lx, ly);
        m.px[static_cast<size_t>(ly) * static_cast<size_t>(m.w) + static_cast<size_t>(lx)] = static_cast<uint8_t>(v);
        m.x0 = std::min(m.x0, static_cast<int>(lx));
        m.x1 = std::max(m.x1, static_cast<int>(lx) + 1);
        m.y0 = std::min(m.y0, static_cast<int>(ly));
        m.y1 = std::max(m.y1, static_cast<int>(ly) + 1);
    }
    return m;
}
struct Read { std::string text; int x0, y0, x1, y1; std::vector<int> at; };   // a line of boxes and where each begins
static std::vector<Read> lines(const Image &m) {
    std::vector<Read> r;
    std::vector<bool> row(static_cast<size_t>(m.h) + 1u, false);
    for (int y = m.y0; y < m.y1; ++y) for (int x = m.x0; x < m.x1; ++x) if (m.ink(x, y)) { row[static_cast<size_t>(y)] = true; break; }
    for (int y = 0; y < m.h; ++y) {
        if (!row[static_cast<size_t>(y)]) continue;
        Read l = {"", m.w, y, 0, y, {}};
        while (row[static_cast<size_t>(l.y1)]) ++l.y1;
        for (int x = m.x0; x < m.x1; ++x) {
            const auto any = [&](int c) { for (int k = l.y0; k < l.y1; ++k) if (m.ink(c, k)) return true; return false; };
            if (!any(x)) continue;
            int e = x, top = l.y1, end = l.y0;
            while (e < m.x1 && any(e)) ++e;
            for (int k = l.y0; k < l.y1; ++k) for (int c = x; c < e; ++c) if (m.ink(c, k)) { top = std::min(top, k); end = std::max(end, k + 1); }
            int code = 0;
            for (int bit = 0; bit < 7; ++bit) code |= m.ink(x + 2 + (e - x - 4) * (2 * (bit % 2) + 1) / 4, top + 2 + (end - top - 4) * (2 * (bit / 2) + 1) / 8) << bit;
            l.text += static_cast<char>(code);
            l.at.push_back(x);
            l.x0 = std::min(l.x0, x);
            l.x1 = e;
            x = e;
        }
        y = l.y1;
        r.push_back(l);
    }
    return r;
}
static void show(const std::vector<uint32_t> &s, uint32_t rot, int64_t utc, int32_t percent = -1, bool charging = false) {
    wipe(gCanvas);
    gCanvas.turned = rot;
    draw(gCanvas, *reinterpret_cast<const Sheet *>(s.data()), utc, percent, charging);
}
static std::tm calendar(int64_t local) {
    const std::time_t t = static_cast<std::time_t>(local);
    std::tm r = {};
    gmtime_r(&t, &r);
    return r;
}
static bool isTime(const std::string &t, int from) { return t.size() > static_cast<size_t>(from) && t[static_cast<size_t>(from)] >= '0' && t[static_cast<size_t>(from)] <= '9'; }

constexpr long kDay = 20813;   // 26 December 2026
constexpr int64_t kMidnight = kDay * 86400LL;

// ---- The tests ----
static void testReadBack() {
    int height[2][2] = {}, count = 0;
    for (int style = 1; style <= 2; ++style) {
        const std::vector<uint32_t> both[2] = {sheet(style, kDay, 7, {0, 0, 0}, 0), sheet(style, kDay, 7)};
        for (const std::vector<uint32_t> &s : both) { const char *bad = faultOf(s.data(), sizeOf(s)); CHECK(!bad, "style %d: %s", style, bad); }
        for (int k = 0; k < 96; ++k) {
            const int64_t local = kMidnight + k * (3600 + 9 * 60 + 7);
            const uint32_t rot = static_cast<uint32_t>(k) & 3u;
            const bool h24 = (k / 4) % 2 == 0;
            show(both[h24 ? 1 : 0], rot, local);
            const Image m = seen(rot);
            const std::vector<Read> r = lines(m);
            const std::tm t = calendar(local);
            const int hour = h24 ? t.tm_hour : t.tm_hour % 12 == 0 ? 12 : t.tm_hour % 12;
            char time[8], hh[8], mm[8], date[16];
            std::snprintf(time, sizeof(time), h24 ? "%02d:%02d" : "%d:%02d", hour, t.tm_min);
            std::snprintf(hh, sizeof(hh), "%02d", hour);
            std::snprintf(mm, sizeof(mm), "%02d", t.tm_min);
            std::snprintf(date, sizeof(date), "%c%ld", style == 1 ? 'L' : 's', static_cast<long>(local / 86400));
            const std::vector<std::string> want = style == 1 ? std::vector<std::string>{date, time} : std::vector<std::string>{hh, mm, date};
            CHECK(r.size() == want.size(), "style %d turned %u: %zu lines", style, rot, r.size());
            for (size_t i = 0; i < r.size() && i < want.size(); ++i) {
                CHECK(r[i].text == want[i], "style %d: read %s, want %s", style, r[i].text.c_str(), want[i].c_str());
                CHECK(std::abs((r[i].x0 + r[i].x1) / 2 - m.w / 2) < kSwayX + 30, "line %zu is not in the middle: %d..%d of %d", i, r[i].x0, r[i].x1, m.w);
                CHECK(r[i].x0 >= 60 && r[i].x1 <= m.w - 60 && r[i].y0 >= 40 && r[i].y1 <= m.h - 40, "line %zu: %d..%d, %d..%d", i, r[i].x0, r[i].x1, r[i].y0, r[i].y1);
                ++count;
            }
            if (r.size() != want.size()) continue;
            const Read &clock = style == 1 ? r[1] : r[0];
            height[style - 1][rot & 1u] = clock.y1 - clock.y0;
            if (style == 1) CHECK(clock.y1 < m.h * 36 / 100, "in the upper third: %d of %d", clock.y1, m.h);
            CHECK((clock.y1 - clock.y0) > 3 * (style == 1 ? r[0].y1 - r[0].y0 : r[2].y1 - r[2].y0), "the clock is what one sees first");
        }
    }
    CHECK(height[0][0] != height[0][1] && height[1][0] != height[1][1], "landscape and portrait have designs of their own");
    CHECK(count == 96 * 5, "%d", count);
}

static void testSpacing() {   // 1 and 4 as close as the font wants, the rest evenly; the colon stands as high as between digits
    for (int style = 1; style <= 2; ++style) for (const uint32_t rot : {0u, 1u}) {
        const std::vector<uint32_t> s = sheet(style, kDay, 1);
        const OpdDesign &d = opdDesigns[style - 1][rot ? 0 : 1];
        const double even = d.time * (kStep - d.tight / 1000), close = even + d.time * kPair14;
        show(s, rot, kMidnight + 14 * 3600 + 47 * 60);
        const std::vector<Read> r = lines(seen(rot));
        const Read *const hours = r.size() == (style == 1 ? 2u : 3u) ? &r[style == 1 ? 1 : 0] : nullptr, *const minutes = hours && style == 2 ? &r[1] : hours;
        CHECK(hours && hours->text == (style == 1 ? "14:47" : "14") && minutes->text == (style == 1 ? "14:47" : "47"), "style %d", style);
        if (!hours || hours->at.size() < 2u || minutes->at.size() < 2u) continue;
        const size_t last = minutes->at.size() - 1u;
        CHECK(std::abs(hours->at[1] - hours->at[0] - close) <= 2, "%d, want %.1f", hours->at[1] - hours->at[0], close);
        CHECK(std::abs(minutes->at[last] - minutes->at[last - 1u] - even) <= 2, "%d, want %.1f", minutes->at[last] - minutes->at[last - 1u], even);
        const Plan &p = reinterpret_cast<const Sheet *>(s.data())->plans[rot ? 0 : 1];
        CHECK(p.cuts[kColon].top < p.cuts[kTime0].top, "%d", p.cuts[kColon].top);
    }
}

// One picture at every edge, against the plain rule: what is on the screen is there, what is not is nowhere.
static void testEdges() {
    std::vector<uint32_t> s = sheet(1, kDay, 1);
    const Sheet &h = *reinterpret_cast<const Sheet *>(s.data());
    const Cut &cut = h.plans[0].cuts[kSmall0 + 6u];
    std::vector<uint8_t> px;
    OpdInk ink = {};
    fontInk(nullptr, kOpdFontPlain, opdDesigns[0][0].small, "6", -1, &ink);
    px.assign(ink.px, ink.px + ink.w * ink.h);
    std::free(ink.px);
    for (uint32_t rot = 0; rot < 4u; ++rot) {
        const int w = (rot & 1u) ? kH : kW, height = (rot & 1u) ? kW : kH;
        const int xs[] = {-ink.w - 5, -7, 0, w / 2, w - 6, w + 3}, ys[] = {-9, 0, height / 2, height - 11, height + 200};
        for (const int x : xs) for (const int y : ys) for (const int part : {ink.w, 9, 0}) {
            wipe(gCanvas);
            gCanvas.turned = rot;
            put(gCanvas, h, cut, x - cut.left, y - cut.top, 255u, part);
            put(gCanvas, h, cut, x - cut.left, y - cut.top, 90u, part);   // the darker one leaves it as it is
            size_t want = 0, have = 0, wrong = 0;
            const Box b = gCanvas.dirty;
            for (int32_t v = b.y0; v < b.y1; ++v) for (int32_t u = b.x0; u < b.x1; ++u) {
                const uint32_t grey = gMemory[static_cast<size_t>(v) * kW + static_cast<size_t>(u)] & 0xffu;
                if (grey == 0u) continue;
                ++have;
                int32_t lx = 0, ly = 0;
                opd2515_touch::physToLogicalPx(u, v, static_cast<uint8_t>(rot), lx, ly);
                const int cx = lx - x, cy = ly - y;
                wrong += cx < 0 || cy < 0 || cx >= std::min(ink.w, part) || cy >= ink.h || px[static_cast<size_t>(cy * ink.w + cx)] != grey;
            }
            for (int cy = 0; cy < ink.h; ++cy) for (int cx = 0; cx < std::min(ink.w, part); ++cx)
                want += px[static_cast<size_t>(cy * ink.w + cx)] != 0 && x + cx >= 0 && x + cx < w && y + cy >= 0 && y + cy < height;
            CHECK(want == have && wrong == 0, "turned %u at %d, %d: %zu of %zu, %zu wrong", rot, x, y, have, want, wrong);
        }
    }
    wipe(gCanvas);
    CHECK(std::count(gMemory.begin(), gMemory.end(), kBlack) == static_cast<ptrdiff_t>(gMemory.size()), "something is left");
}

static void testMidnight() {
    // Shanghai: UTC+8, no change. The tablet sleeps from the 26th on, nobody hands over anything new.
    const std::vector<uint32_t> z = sheet(1, kDay, 7, {28800, 0, 0});
    const auto date = [&](int64_t utc, const std::vector<uint32_t> &s) -> std::string {
        show(s, 1u, utc, -1, true);
        const std::vector<Read> r = lines(seen(1u));
        CHECK(!r.empty() && isTime(r.back().text, 0), "the time is there");
        return r.size() == 2u ? r[0].text : "none";
    };
    const int64_t eve = kMidnight + 86400 - 28800;   // 00:00 of the 27th in Shanghai
    CHECK(date(eve - 1, z) == "L20813", "%s", date(eve - 1, z).c_str());
    CHECK(date(eve, z) == "L20814", "%s", date(eve, z).c_str());
    for (int d = 0; d < 7; ++d) CHECK(date(kMidnight - 28800 + d * 86400LL + 43000, z) == "L" + std::to_string(kDay + d), "day %d", d);
    CHECK(date(kMidnight - 28800 + 7 * 86400LL - 1, z) == "L20819", "the last second of the last day");
    CHECK(date(kMidnight - 28800 + 7 * 86400LL, z) == "none", "rather no date than a wrong one");
    CHECK(date(kMidnight - 28800 - 1, z) == "none", "the clock was set back");
    // Summer time begins in the week: the day changes an hour earlier in UTC.
    const std::vector<uint32_t> change = sheet(1, kDay, 7, {3600, 7200, kMidnight + 86400});
    CHECK(date(kMidnight + 2 * 86400 - 7200, change) == "L20815" && date(kMidnight + 2 * 86400 - 7201, change) == "L20814", "summer time");
    CHECK(date(kMidnight + 86400 - 3600, change) == "L20814" && date(kMidnight + 86400 - 3601, change) == "L20813", "the day before it");
    std::vector<uint32_t> full = sheet(1, kDay, 8);   // no room for a ninth
    CHECK(!faultOf(full.data(), sizeOf(full)), "eight days");
    for (const int d : {7, 8, 9}) {
        show(full, 0u, kMidnight + d * 86400LL);
        CHECK(lines(seen(0u)).size() == (d == 7 ? 2u : 1u), "day %d", d);
    }
    reinterpret_cast<Sheet *>(full.data())->days = 7u;   // the number counts, not what lies behind it
    show(full, 0u, kMidnight + 7 * 86400LL);
    CHECK(lines(seen(0u)).size() == 1u, "a line that is not announced");
    // What opd-tuned counts as today, against the calendar of the C library.
    for (int64_t t = 1700000000; t < 1900000000; t += 7654321) for (const long offset : {-43200L, -12600L, 0L, 20700L, 28800L, 50400L}) {
        const std::tm want = calendar(t + offset), have = calendar(opdToday(static_cast<time_t>(t), offset) * 86400LL);
        CHECK(want.tm_yday == have.tm_yday && want.tm_year == have.tm_year, "%lld %ld", static_cast<long long>(t), offset);
        CHECK(dayOf(t + offset) == opdToday(static_cast<time_t>(t), offset) && minuteOfDay(t + offset) == want.tm_hour * 60 + want.tm_min, "the driver's day");
    }
    CHECK(opdToday(86400 * 3, 0) < 0, "a clock that was never set");
    CHECK(dayOf(-1) == -1 && dayOf(0) == 0 && minuteOfDay(-60) == 1439, "before 1970");
}

static void testBattery() {
    for (int style = 1; style <= 2; ++style) {
        const std::vector<uint32_t> s = sheet(style, kDay, 1);
        for (const uint32_t rot : {0u, 3u}) for (const int percent : {-1, 0, 3, 10, 19, 20, 21, 64, 99, 100}) for (const bool charging : {false, true}) {
            show(s, rot, kMidnight + 4000, percent, charging);
            const Image m = seen(rot);
            const std::vector<Read> r = lines(m);
            const bool want = percent >= 0 && (charging || style == 2 || percent <= 20);
            CHECK(r.size() == (style == 1 ? 2u : 3u) + (want ? 1u : 0u), "style %d %d%% %d: %zu lines", style, percent, charging, r.size());
            if (!want || r.size() < 3u) continue;
            const Read &b = r.back();   // the lowest line: shell, digits, %, bolt. The shell and the bolt are no boxes with a code
            const std::string number = std::to_string(percent) + "%";
            const size_t knob = b.at.size() - number.size() - (charging ? 1u : 0u);
            CHECK(knob >= 1u && knob <= 2u && b.text.substr(knob, number.size()) == number, "style %d: read %s, want %s", style, b.text.c_str(), number.c_str());
            // The charge: along the middle of the battery, between its walls.
            const int y = (b.y0 + b.y1) / 2, wall = b.at[0];
            int x = wall, lit = 0, room = 0;
            const int end = b.at[knob];
            while (x < end && m.ink(x, y)) ++x;                       // the left wall
            int gap = x;
            while (gap < end && !m.ink(gap, y)) ++gap;                // the gap before the charge
            for (x = gap; x < end && m.ink(x, y); ++x) ++lit;
            const Plan &p = reinterpret_cast<const Sheet *>(s.data())->plans[rot & 1u ? 0 : 1];
            room = p.cuts[kFill].w;
            CHECK(std::abs(lit - std::max(room * percent / 100, 3)) <= 1, "%d%%: %d of %d", percent, lit, room);
            CHECK(lit > 0 && room < p.cuts[kShell].w, "%d%%", percent);
        }
    }
}

static void testMoves() {
    for (uint32_t m = 0; m < 3000u; ++m) {
        CHECK(swayX(m) != swayX(m + 1u) || swayY(m) != swayY(m + 1u), "%u", m);
        CHECK(std::abs(swayX(m) - swayX(m + 1u)) <= 4 && std::abs(swayY(m) - swayY(m + 1u)) <= 4, "%u", m);
        CHECK(std::abs(swayX(m)) <= kSwayX && std::abs(swayY(m)) <= kSwayY, "%u: %d %d", m, swayX(m), swayY(m));
    }
    for (int style = 1; style <= 2; ++style) {   // whatever is lit lies in the box that is cleaned; nothing is left of the picture before
        const std::vector<uint32_t> s = sheet(style, kDay, 7);
        for (uint32_t rot = 0; rot < 4u; ++rot) for (const uint32_t m : {0u, 17u, 23u, 391u, 408u}) {
            show(s, rot, kMidnight + 3600 * 20 + m * 60, 100, true);
            const Box b = gCanvas.dirty;
            size_t outside = 0, odd = 0, on = 0;
            for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
                const uint32_t v = gMemory[static_cast<size_t>(y) * kW + static_cast<size_t>(x)];
                if (v == kBlack) continue;
                ++on;
                outside += x < b.x0 || x >= b.x1 || y < b.y0 || y >= b.y1;
                odd += (v >> 24) != 0xffu || ((v >> 16) & 0xffu) != (v & 0xffu) || ((v >> 8) & 0xffu) != (v & 0xffu);
            }
            CHECK(outside == 0 && odd == 0 && on > 10000 && b.x0 >= 0 && b.y0 >= 0 && b.x1 <= kW && b.y1 <= kH, "%zu %zu %zu", outside, odd, on);
        }
        wipe(gCanvas);
        CHECK(std::count(gMemory.begin(), gMemory.end(), kBlack) == static_cast<ptrdiff_t>(gMemory.size()), "something is left");
    }
}

static void testPacking() {   // what comes out of the driver's reader is what went in
    std::srand(7);
    std::vector<uint8_t> room(1u << 20);
    for (int n = 0; n < 400; ++n) {
        const int w = 1 + std::rand() % 700, h = 1 + std::rand() % 9, kind = n % 4;
        std::vector<uint8_t> px(static_cast<size_t>(w * h));
        for (size_t i = 0; i < px.size(); ++i) px[i] = static_cast<uint8_t>(kind == 0 ? std::rand() : kind == 1 ? 0 : kind == 2 ? 255 : (i / 97) % 3 == 0 ? 0 : (i / 97) % 3 == 1 ? 255 : std::rand());
        OpdBuild b = {room.data(), 0, room.size()};
        CHECK(opdPack(&b, px.data(), w, h) == 0, "%d", n);
        std::vector<uint8_t> packed(room.begin(), room.begin() + static_cast<ptrdiff_t>(b.size)), out;
        Reader r = {packed.data(), packed.data() + packed.size()};
        for (int y = 0; y < h; ++y) for (int x = 0; x < w;) {
            uint32_t grey = 0;
            const int32_t k = stretch(r, w - x, grey);
            if (k == 0) { CHECK(false, "it ends early"); return; }
            out.insert(out.end(), static_cast<size_t>(k), static_cast<uint8_t>(grey));
            x += k;
        }
        CHECK(out == px && r.next == r.end, "%d", n);
        OpdBuild small = {room.data(), 0, b.size - 1};
        CHECK(opdPack(&small, px.data(), w, h) != 0 && small.size < b.size, "it must not write over the end");
    }
}

// ---- What comes in is not trusted ----
static const char *with(std::vector<uint32_t> s, void (*spoil)(Sheet &)) {
    spoil(*reinterpret_cast<Sheet *>(s.data()));
    const char *bad = faultOf(s.data(), s.size() * 4u);
    return bad ? bad : "";
}
static void testRefused() {
    std::vector<uint32_t> good = sheet(1, kDay, 7);
    good.resize(sizeOf(good) / 4u + 1u);
    reinterpret_cast<Sheet *>(good.data())->size = static_cast<uint32_t>(good.size() * 4u);
    CHECK(!faultOf(good.data(), good.size() * 4u), "it starts from a good one");
    static uint32_t end;
    end = static_cast<uint32_t>(good.size() * 4u);
#define REFUSED(change) do { const char *why = with(good, [](Sheet &s) { change; }); CHECK(*why, "taken: %s", #change); } while (0)
    REFUSED(s.magic ^= 1u); REFUSED(s.version = 2u); REFUSED(s.size -= 4u); REFUSED(s.size += 4u); REFUSED(s.offset = 86401); REFUSED(s.after = -86401); REFUSED(s.h24 = 2u);
    REFUSED(s.days = 9u); REFUSED(s.days = 0xffffffffu); REFUSED(s.days = 6u); REFUSED(s.days = 8u); REFUSED(s.firstDay = -1); REFUSED(s.firstDay = 0x7fffffff); REFUSED(s.change = -1); REFUSED(s.change = 1LL << 62);
    REFUSED(s.plans[0].rows = 0u); REFUSED(s.plans[1].rows = 3u); REFUSED(s.plans[1].below = 101u); REFUSED(s.plans[0].track = -32768); REFUSED(s.plans[0].track = 201); REFUSED(s.plans[1].track = 190);
    REFUSED(s.plans[0].kern[9][9] = 201); REFUSED(s.plans[1].kern[0][0] = -32768); REFUSED(s.plans[1].kern[3][3] = 190);
    REFUSED(s.plans[0].hours.align = 3u); REFUSED(s.plans[0].date.level = 0u); REFUSED(s.plans[0].date.level = 256u); REFUSED(s.plans[1].battery.x = 841); REFUSED(s.plans[1].minutes.x = -32768);
    REFUSED(s.plans[0].hours.y = 200); REFUSED(s.plans[0].battery.y = 1660); REFUSED(s.plans[1].battery.y = 2500); REFUSED(s.plans[1].date.y = 60); REFUSED(s.plans[1].date.y = -32768);
    REFUSED(s.plans[1].hours.x = 300); REFUSED(s.plans[0].date.align = kLeft; s.plans[0].date.x = 1100); REFUSED(s.plans[0].date.align = kRight; s.plans[0].date.x = -1100);
    REFUSED(s.plans[0].cuts[0].at = 0u); REFUSED(s.plans[0].cuts[0].at = sizeof(Sheet) - 1u); REFUSED(s.plans[1].cuts[kColon].at = end); REFUSED(s.plans[1].cuts[kColon].at = end - 1u);
    REFUSED(s.plans[1].cuts[9].at = 0xffffffffu); REFUSED(s.plans[0].cuts[5].w = 0u); REFUSED(s.plans[0].cuts[5].h = 0u); REFUSED(s.plans[0].cuts[5].w = 65535u); REFUSED(s.plans[0].cuts[5].h = 65535u);
    REFUSED(s.plans[0].cuts[5].w -= 1u); REFUSED(s.plans[0].cuts[kPercent].left = -32768); REFUSED(s.plans[0].cuts[kPercent].top = 32767); REFUSED(s.plans[0].cuts[kBoltCut].advance = -1);
    REFUSED(s.plans[0].cuts[kSmall0 + 9u].advance = 32767); REFUSED(s.plans[1].cuts[3].advance = 2000); REFUSED(s.plans[1].cuts[kDate0 + 6u].advance = 1700); REFUSED(s.plans[1].cuts[kDate0].spare = 1u);
    REFUSED(s.plans[1].cuts[kDate0 + 7u].w = 5u);
    REFUSED(s.plans[1].cuts[kDate0].at = 4u; s.plans[1].cuts[kDate0].w = 1u; s.plans[1].cuts[kDate0].h = 1u);   // the head is no picture
    std::vector<uint32_t> longer = good;   // more than it says: it is given back later with the size it says
    longer.resize(good.size() + 16u);
    CHECK(faultOf(longer.data(), longer.size() * 4u), "taken with bytes behind its end");
    std::vector<uint32_t> nine = sheet(1, kDay, 8);
    reinterpret_cast<Sheet *>(nine.data())->days = 9u;
    const char *const why = faultOf(nine.data(), sizeOf(nine));   // for this reason, before it looks for a ninth picture
    CHECK(why && std::strcmp(why, "days") == 0, "nine days: %s", why ? why : "taken");
    CHECK(faultOf(good.data(), 0) && faultOf(good.data(), sizeof(Sheet) - 1u) && faultOf(good.data(), kSheetMost + 1u), "sizes");
    for (size_t cut = sizeof(Sheet); cut < good.size() * 4u; cut += 977u) {   // cut short, with the size it says it has
        std::vector<uint32_t> s(good.begin(), good.begin() + static_cast<ptrdiff_t>(cut / 4u));
        reinterpret_cast<Sheet *>(s.data())->size = static_cast<uint32_t>(s.size() * 4u);
        CHECK(faultOf(s.data(), s.size() * 4u), "%zu bytes", s.size() * 4u);
    }
}
static void testAnything() {
    // Numbers changed at random, most of them in the head. What is refused is refused; what is taken must be drawn without leaving any memory, and
    // on the glass. The sanitizers watch both buffers.
    std::srand(20813);
    int taken = 0, refused = 0;
    for (int n = 0; n < 30000; ++n) {
        static std::vector<uint32_t> good[2];
        if (good[0].empty()) for (int i = 0; i < 2; ++i) {
            good[i] = sheet(i + 1, kDay, 7);
            good[i].resize(sizeOf(good[i]) / 4u + 1u);
            reinterpret_cast<Sheet *>(good[i].data())->size = static_cast<uint32_t>(good[i].size() * 4u);
        }
        static std::vector<uint32_t> s;
        if (n % 3 == 0) s = good[n / 3 % 2];
        uint16_t *half = reinterpret_cast<uint16_t *>(s.data());
        const size_t head = sizeof(Sheet) / 2u, all = s.size() * 2u, where = std::rand() % 8 ? static_cast<size_t>(std::rand()) % head : static_cast<size_t>(std::rand()) % all;
        static const uint16_t kOdd[] = {0u, 1u, 255u, 256u, 0x7fffu, 0x8000u, 0xffffu, 0xff00u};
        const int how = std::rand() % 3;
        const uint16_t was = half[where];
        half[where] = static_cast<uint16_t>(how == 0 ? kOdd[std::rand() % 8] : how == 1 ? was + std::rand() % 41 - 20 : std::rand());
        if (faultOf(s.data(), s.size() * 4u)) { ++refused; half[where] = was; continue; }
        if (++taken % 12) continue;
        show(s, static_cast<uint32_t>(n) & 3u, kMidnight + std::rand() % 700000 - 40000, std::rand() % 130 - 5, n % 2 == 0);
        const Box b = gCanvas.dirty;
        CHECK(b.x0 >= 0 && b.y0 >= 0 && b.x1 <= kW && b.y1 <= kH, "%d %d %d %d", b.x0, b.y0, b.x1, b.y1);
    }
    CHECK(taken > 2500 && refused > 2500, "%d taken, %d refused", taken, refused);
    wipe(gCanvas);
    CHECK(std::count(gMemory.begin(), gMemory.end(), kBlack) == static_cast<ptrdiff_t>(gMemory.size()), "something is left");
    // One that never passed the check: pictures without an end, far outside. The driver does not draw it, and if it did, nothing would happen.
    std::vector<uint32_t> s = sheet(1, kDay, 7);
    Sheet &h = *reinterpret_cast<Sheet *>(s.data());
    for (Plan &p : h.plans) for (Cut &c : p.cuts) { c.at = h.size - 3u; c.left = static_cast<int16_t>(c.left - 900); c.top = 900; }
    show(s, 1u, kMidnight, 100, true);
    wipe(gCanvas);
}

static void testBuilderFails() {   // no font, no date, no room: no sheet, and nothing lost (the leak checker counts)
    static int left;
    const OpdZone kUtc = {0, 0, 0};
    OpdDraw d = kDraw;
    d.ink = [](void *w, OpdFont f, double size, const char *t, int part, OpdInk *o) { return left-- > 0 ? fontInk(w, f, size, t, part, o) : -1; };
    for (left = 0; left < 57; left += 7) { const int start = left; const Free s = {opdSheet(&d, 1, kUtc, 1, kDay, 7)}; CHECK(!s.p, "%d", start); left = start; }
    d = kDraw;
    d.day = [](void *, int, long, char *, size_t) { return -1; };
    const Free a = {opdSheet(&d, 2, kUtc, 1, kDay, 7)}, b = {opdSheet(&kDraw, 3, kUtc, 1, kDay, 7)}, c = {opdSheet(&kDraw, 1, kUtc, 1, kDay, 9)}, e = {opdSheet(&kDraw, 1, kUtc, 1, kDay, 0)};
    CHECK(!a.p && !b.p && !c.p && !e.p, "made from nothing");
    d = kDraw;
    d.ink = [](void *, OpdFont, double, const char *, int, OpdInk *o) { o->w = 2048; o->h = 1024; o->px = static_cast<uint8_t *>(std::malloc(2048 * 1024)); std::memset(o->px, 77, 2048 * 1024); return 0; };
    const Free f = {opdSheet(&d, 1, kUtc, 1, kDay, 7)};
    CHECK(!f.p, "larger than the driver takes");
}

// The time zone. The rules are written out, so that the test needs no zone files; the moments are the published ones.
static void testZone(const char *rule, time_t now, long offset, time_t change, long after) {
    setenv("TZ", rule, 1);
    tzset();
    const OpdZone z = opdZone(now);
    CHECK(z.offset == offset && z.change == change && z.after == after, "%s: %ld, %lld, %ld", rule, z.offset, static_cast<long long>(z.change), z.after);
    if (change == 0) return;
    CHECK(opdOffset(change - 1) == offset && opdOffset(change) == after, "%s: the change", rule);
    CHECK(opdZone(change).offset == after && opdZone(change - 1).change == change, "%s: around it", rule);
}
static void testZones() {
    const time_t christmas = 1798221600, july = 1814400000;
    testZone("CST-8", christmas, 28800, 0, 0);                                            // China: no summer time
    testZone("CET-1CEST,M3.5.0,M10.5.0/3", christmas, 3600, 1806195600, 7200);            // 28 March 2027, 01:00 UTC
    testZone("CET-1CEST,M3.5.0,M10.5.0/3", july, 7200, 1824944400, 3600);                 // 31 October 2027, 01:00 UTC
    testZone("AEST-10AEDT,M10.1.0,M4.1.0/3", christmas, 39600, 1806768000, 36000);        // Sydney, 4 April 2027, 03:00
    testZone("NST3:30NDT,M3.2.0,M11.1.0", christmas, -12600, 1805002200, -9000);          // Newfoundland, 14 March 2027, 02:00
    // When to look at the calendar again: once for every midnight, also when the day got longer or the tablet moved west.
    time_t armed = 0;
    const long day = opdToday(christmas, 28800);
    CHECK(opdNextDay(&armed, day, 28800) == (day + 1) * 86400L - 28800 && opdNextDay(&armed, day, 28800) == 0, "once");
    CHECK(opdNextDay(&armed, day, 3600) == (day + 1) * 86400L - 3600 && opdNextDay(&armed, -1, 0) == 0, "another midnight");
}

int main() {
    testZones();
    testReadBack();
    testSpacing();
    testEdges();
    testMidnight();
    testBattery();
    testMoves();
    testPacking();
    testRefused();
    testAnything();
    testBuilderFails();
    if (gFail) { std::fprintf(stderr, "aod_face_host_test: %d failure(s)\n", gFail); return 1; }
    std::printf("aod_face_host_test: ALL PASSED (192 pictures read back in 4 positions, spacing, edges, midnight and a week asleep, battery, moves, packing, 30000 spoilt sheets, time zones)\n");
    return 0;
}
