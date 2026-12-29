// SPDX-License-Identifier: BSD-2-Clause-Patent
// The picture of the always-on display from ready-made pieces. opd-tuned draws digits, date lines and battery with the system's own font on the
// tablet (tools/tablet/opd-tuned/opd-face.h) and hands them over as a sheet, kern.opd2515.aod_face: grey pictures and where they stand, for
// landscape and for portrait. The driver keeps the sheet and puts every minute together itself.
//
// A sheet comes from outside: nothing of it is used before faultOf() has seen all of it, and every picture is cut at the edges of the screen
// once more when it is drawn. No kernel, no floating point (Opd2515Aod.cpp, tests/aod_face_host_test.cpp).
#ifndef OPD2515_AOD_FACE_H
#define OPD2515_AOD_FACE_H
#include <stddef.h>
#include <stdint.h>

namespace opd2515_aod {

// ---- 1. The time ----
// Local time: what is added to UTC, and the next change of that (summer time) as long as it is known.
struct Zone {
    int32_t offset;    // seconds
    int64_t change;    // UTC seconds, 0 = none is known
    int32_t after;
};
constexpr int64_t localOf(const Zone &z, int64_t utc) { return utc + (z.change != 0 && utc >= z.change ? z.after : z.offset); }
constexpr int32_t minuteOfDay(int64_t local) { return static_cast<int32_t>(((local % 86400) + 86400) % 86400 / 60); }
constexpr int64_t dayOf(int64_t local) { return local / 86400 - (local % 86400 < 0 ? 1 : 0); }   // since 1970

// Against burn-in the whole picture moves by four pixels every minute, in two triangle waves: 34 and 46 minutes, which meet again after 13 hours.
constexpr int32_t kSwayX = 34, kSwayY = 46;
constexpr int32_t triangle(uint32_t n, uint32_t period) { return static_cast<int32_t>(n % period < period / 2u ? n % period : period - n % period); }
constexpr int32_t swayX(uint32_t minute) { return triangle(minute, 34u) * 4 - kSwayX; }
constexpr int32_t swayY(uint32_t minute) { return triangle(minute, 46u) * 4 - kSwayY; }

// ---- 2. The canvas ----
// The picture is drawn as somebody holds the tablet (logical pixels) and lands turned in the panel's memory, the reverse of physToLogicalPx() in
// Opd2515TouchGesture.h.
constexpr int32_t kGlassW = 1680, kGlassH = 2520;
struct Box { int32_t x0, y0, x1, y1; };   // panel pixels, x1 and y1 not included; empty when x1 <= x0
struct Canvas {
    uint32_t *pixels;
    uint32_t stride;            // pixels in a row of the memory
    int32_t panelW, panelH;
    uint32_t turned;            // quarters clockwise, as CGDisplayRotation counts
    Box dirty;                  // what is not black
    int32_t width() const { return (turned & 1u) != 0u ? panelH : panelW; }
    int32_t height() const { return (turned & 1u) != 0u ? panelW : panelH; }
};
constexpr uint32_t kBlack = 0xff000000u;

struct Walk { ptrdiff_t at, right, down; };   // where a logical pixel lies, and its neighbours
inline Walk walkOf(const Canvas &c, int32_t x, int32_t y) {
    const ptrdiff_t s = static_cast<ptrdiff_t>(c.stride), mx = c.panelW - 1, my = c.panelH - 1;
    switch (c.turned & 3u) {
    case 1u: return {(my - x) * s + y, -s, 1};
    case 2u: return {(my - y) * s + (mx - x), -1, -s};
    case 3u: return {x * s + (mx - y), s, -1};
    default: return {y * s + x, 1, s};
    }
}
inline void grow(Box &b, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (b.x1 <= b.x0) { b = {x0, y0, x1, y1}; return; }
    if (x0 < b.x0) b.x0 = x0;
    if (y0 < b.y0) b.y0 = y0;
    if (x1 > b.x1) b.x1 = x1;
    if (y1 > b.y1) b.y1 = y1;
}
inline void note(Canvas &c, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {   // a logical area, last pixels included
    switch (c.turned & 3u) {
    case 1u: grow(c.dirty, y0, c.panelH - 1 - x1, y1 + 1, c.panelH - x0); break;
    case 2u: grow(c.dirty, c.panelW - 1 - x1, c.panelH - 1 - y1, c.panelW - x0, c.panelH - y0); break;
    case 3u: grow(c.dirty, c.panelW - 1 - y1, x0, c.panelW - y0, x1 + 1); break;
    default: grow(c.dirty, x0, y0, x1 + 1, y1 + 1); break;
    }
}
inline void wipe(Canvas &c) {
    for (int32_t y = c.dirty.y0; y < c.dirty.y1; ++y) {
        uint32_t *p = c.pixels + static_cast<ptrdiff_t>(y) * static_cast<ptrdiff_t>(c.stride);
        for (int32_t x = c.dirty.x0; x < c.dirty.x1; ++x) p[x] = kBlack;
    }
    c.dirty = {0, 0, 0, 0};
}
constexpr int32_t least(int32_t a, int32_t b) { return a < b ? a : b; }
constexpr int32_t most(int32_t a, int32_t b) { return a > b ? a : b; }

// ---- 3. The sheet ----
constexpr uint32_t kSheetMagic = 0x46444f41u, kSheetVersion = 1u, kSheetMost = 1u << 20, kDaysMost = 8u;
// The pieces of one orientation.
enum : uint32_t { kTime0 = 0u, kColon = 10u, kSmall0 = 11u, kPercent = 21u, kBoltCut = 22u, kShell = 23u, kFill = 24u, kDate0 = 25u, kCuts = kDate0 + kDaysMost };
enum : uint16_t { kMiddle = 0u, kLeft = 1u, kRight = 2u };

struct Cut {            // one picture, 0 black to 255 white, row by row: 0 and 255 are followed by how many more of them come, other greys stand alone
    uint32_t at;        // where it begins in the sheet
    uint16_t w, h;
    int16_t left, top;  // from the pen on the baseline to its upper left corner; above the line is negative
    int16_t advance;    // to the pen of the next one
    uint16_t spare;
};
struct Spot {           // a line of text
    int16_t x, y;       // from the middle of the screen; the baseline from its upper edge
    uint16_t align, level;   // which end of the line stands at x; how bright white is, 1 to 255
};
struct Plan {
    uint16_t rows;      // 1 = 09:41 (at `hours`), 2 = the hours above the minutes, without a colon
    uint16_t below;     // the battery is shown up to this charge, and always while it charges
    int16_t track;      // between two characters of the time, added to what they need
    int16_t kern[10][10];
    uint16_t spare;
    Spot hours, minutes, date, battery;
    Cut cuts[kCuts];
};
struct Sheet {
    uint32_t magic, version, size;   // size with everything
    uint32_t days;                   // how many date lines there are, one a day
    int32_t firstDay;                // of them, in days since 1970 in local time
    int32_t offset, after;           // Zone: the time here, and from `change` on
    uint32_t h24;                    // 0 = 1 to 12
    int64_t change;
    Plan plans[2];                   // landscape, portrait
};
static_assert(sizeof(Cut) == 16u && sizeof(Spot) == 8u && sizeof(Plan) == 768u && sizeof(Sheet) == 1576u, "the layout is an agreement with opd-face.h");
constexpr Zone zoneOf(const Sheet &s) { return {s.offset, s.change, s.after}; }

// The next stretch of pixels of one grey: its length, or 0 when the data ends or the stretch would leave the row.
struct Reader { const uint8_t *next, *end; };
inline int32_t stretch(Reader &r, int32_t room, uint32_t &grey) {
    if (r.next >= r.end || room <= 0) return 0;
    grey = *r.next++;
    if (grey != 0u && grey != 255u) return 1;
    if (r.next >= r.end) return 0;
    const int32_t n = *r.next++ + 1;
    return n <= room ? n : 0;
}

// Is it good?
inline bool whole(const uint8_t *base, uint32_t size, const Cut &c) {   // every row is there, to its last pixel
    if (c.at < sizeof(Sheet) || c.at >= size) return false;
    Reader r = {base + c.at, base + size};
    uint32_t grey = 0u;
    for (int32_t v = 0; v < c.h; ++v) for (int32_t u = 0; u < c.w;) {
        const int32_t n = stretch(r, c.w - u, grey);
        if (n == 0) return false;
        u += n;
    }
    return true;
}
constexpr int32_t widest(const Plan &p, uint32_t from, uint32_t count) {
    int32_t w = 0;
    for (uint32_t i = 0u; i < count; ++i) w = most(w, p.cuts[from + i].advance);
    return w;
}
constexpr bool onGlass(const Spot &s, int32_t width, int32_t screen) {   // at every one of the clock's places
    const int32_t x = screen / 2 + s.x - (s.align == kLeft ? 0 : s.align == kRight ? width : width / 2);
    return x >= kSwayX && x + width + kSwayX <= screen;
}
inline const char *faultOf(const uint8_t *base, uint32_t size, const Plan &p, uint32_t days, int32_t w, int32_t h) {
    if (p.rows < 1u || p.rows > 2u || p.below > 100u || p.spare != 0u || p.track < -200 || p.track > 200) return "numbers";
    int32_t apart = most(p.track, 0);
    for (const auto &row : p.kern) for (const int16_t k : row) {
        if (k < -200 || k > 200) return "numbers";
        apart = most(apart, p.track + k);
    }
    const Spot *const spots[4] = {&p.hours, &p.minutes, &p.date, &p.battery};
    for (const Spot *s : spots)
        if (s->align > kRight || s->level < 1u || s->level > 255u || s->x < -w / 2 || s->x > w / 2) return "place";
    for (uint32_t i = 0u; i < kCuts; ++i) {
        const Cut &c = p.cuts[i];
        const bool used = i < kDate0 + days;
        if (!used && (c.at | c.w | c.h) != 0u) return "more pictures than days";
        if (!used) continue;
        if (c.w == 0u || c.h == 0u || c.w > 2048u || c.h > 1024u || c.spare != 0u) return "size of a picture";
        if (!whole(base, size, c)) return "picture outside of the sheet";
        if (c.left < -1024 || c.left > 1024 || c.top < -1024 || c.top > 1024 || c.advance < 0 || c.advance > 2048) return "place of a picture";
        const int32_t first = (i <= kColon ? p.hours : i < kDate0 ? p.battery : p.date).y, second = i < kColon && p.rows == 2u ? p.minutes.y : first;
        if (least(first, second) + c.top < kSwayY || most(first, second) + c.top + c.h + kSwayY > h) return "above or below the screen";
    }
    const int32_t two = 2 * widest(p, kTime0, 10u) + apart;
    const int32_t time = p.rows == 1u ? 2 * two + p.cuts[kColon].advance + 2 * apart : two;
    if (!onGlass(p.hours, time, w) || (p.rows == 2u && !onGlass(p.minutes, two, w))) return "the time is too wide";
    if (days != 0u && !onGlass(p.date, widest(p, kDate0, days), w)) return "the date is too wide";
    if (!onGlass(p.battery, p.cuts[kShell].advance + 3 * widest(p, kSmall0, 10u) + p.cuts[kPercent].advance + p.cuts[kBoltCut].advance, w)) return "the battery is too wide";
    return nullptr;
}
// nullptr = good, else what is wrong. `data` is the driver's own copy, 8 bytes aligned.
inline const char *faultOf(const void *data, size_t size) {
    if (size < sizeof(Sheet) || size > kSheetMost) return "size";
    const Sheet &s = *static_cast<const Sheet *>(data);
    if (s.magic != kSheetMagic || s.version != kSheetVersion || s.size != size) return "not a sheet of this version";
    if (s.offset < -86400 || s.offset > 86400 || s.after < -86400 || s.after > 86400 || s.change < 0 || s.change > 100000000000LL || s.h24 > 1u) return "time";
    if (s.days > kDaysMost || s.firstDay < 0 || s.firstDay > 100000) return "days";
    const uint8_t *const base = static_cast<const uint8_t *>(data);
    const char *bad = faultOf(base, s.size, s.plans[0], s.days, kGlassH, kGlassW);
    return bad ? bad : faultOf(base, s.size, s.plans[1], s.days, kGlassW, kGlassH);
}

// ---- 4. One picture ----
// (x, y): the pen, in logical pixels. Only its first `part` columns. Where two meet, the brighter one stays.
inline void put(Canvas &c, const Sheet &s, const Cut &cut, int32_t x, int32_t y, uint32_t level, int32_t part) {
    const int32_t left = x + cut.left, top = y + cut.top;
    const int32_t x0 = most(-left, 0), y0 = most(-top, 0);
    const int32_t x1 = least(least(cut.w, part), c.width() - left), y1 = least(cut.h, c.height() - top);
    if (x0 >= x1 || y0 >= y1) return;
    note(c, left + x0, top + y0, left + x1 - 1, top + y1 - 1);
    const uint8_t *const base = reinterpret_cast<const uint8_t *>(&s);
    Reader r = {base + cut.at, base + s.size};
    Walk w = walkOf(c, left + x0, top + y0);
    for (int32_t v = 0; v < y1; ++v) {
        uint32_t grey = 0u;
        for (int32_t u = 0, n = 0; u < cut.w; u += n) {
            n = stretch(r, cut.w - u, grey);
            if (n == 0) return;   // not after faultOf()
            const uint32_t lit = (grey * level + 127u) / 255u;
            if (lit == 0u || v < y0) continue;
            for (int32_t k = most(u, x0); k < least(u + n, x1); ++k) {
                uint32_t &pixel = c.pixels[w.at + (k - x0) * w.right];
                if (lit > (pixel & 0xffu)) pixel = kBlack | lit << 16 | lit << 8 | lit;
            }
        }
        if (v >= y0) w.at += w.down;
    }
}

// ---- 5. The face ----
struct Line {
    uint8_t cuts[8];
    uint32_t n;
    void add(uint32_t cut) { if (n < sizeof(cuts)) cuts[n++] = static_cast<uint8_t>(cut); }
    void two(uint32_t from, uint32_t v) { add(from + v / 10u % 10u); add(from + v % 10u); }
};
constexpr int32_t gapAfter(const Plan &p, const Line &l, uint32_t i) {   // the time only: battery and date stand as they are
    if (i + 1u >= l.n || l.cuts[i] > kColon) return 0;
    const uint32_t a = l.cuts[i], b = l.cuts[i + 1u];
    return p.track + (a < 10u && b < 10u ? p.kern[a][b] : 0);
}
inline void put(Canvas &c, const Sheet &sheet, const Plan &p, const Line &l, const Spot &s, uint32_t minute, int32_t charge) {
    int32_t width = 0;
    for (uint32_t i = 0u; i < l.n; ++i) width += p.cuts[l.cuts[i]].advance + gapAfter(p, l, i);
    int32_t x = c.width() / 2 + s.x + swayX(minute) - (s.align == kLeft ? 0 : s.align == kRight ? width : width / 2);
    const int32_t y = s.y + swayY(minute);
    for (uint32_t i = 0u; i < l.n; ++i) {
        const Cut &cut = p.cuts[l.cuts[i]];
        put(c, sheet, cut, x, y, s.level, cut.w);
        if (l.cuts[i] == kShell) {   // the charge in it; something is always left to see
            const Cut &fill = p.cuts[kFill];
            put(c, sheet, fill, x, y, s.level, most((fill.w * charge + 50) / 100, least(fill.w, 3)));
        }
        x += cut.advance + gapAfter(p, l, i);
    }
}

// Draws over a black canvas. The sheet has passed faultOf(). battery: its charge in percent, below 0 = not known: nothing is drawn.
inline void draw(Canvas &c, const Sheet &s, int64_t utc, int32_t battery, bool charging) {
    const Plan &p = s.plans[c.width() > c.height() ? 0 : 1];
    const int64_t local = localOf(zoneOf(s), utc);
    const uint32_t minute = static_cast<uint32_t>(utc / 60), now = static_cast<uint32_t>(minuteOfDay(local)), hour = s.h24 != 0u ? now / 60u : (now / 60u + 11u) % 12u + 1u;
    Line time = {{}, 0u};
    if (p.rows == 2u || s.h24 != 0u || hour > 9u) time.two(kTime0, hour); else time.add(kTime0 + hour);
    if (p.rows == 2u) {
        put(c, s, p, time, p.hours, minute, 0);
        time.n = 0u;
    } else {
        time.add(kColon);
    }
    time.two(kTime0, now % 60u);
    put(c, s, p, time, p.rows == 2u ? p.minutes : p.hours, minute, 0);

    // The line of this day, if there is one: rather none than the date of another day.
    const int64_t day = dayOf(local) - s.firstDay;
    if (day >= 0 && day < static_cast<int64_t>(s.days)) {
        Line date = {{}, 0u};
        date.add(kDate0 + static_cast<uint32_t>(day));
        put(c, s, p, date, p.date, minute, 0);
    }
    if (battery < 0 || (!charging && battery > p.below)) return;
    const uint32_t percent = battery > 100 ? 100u : static_cast<uint32_t>(battery);
    Line power = {{}, 0u};
    power.add(kShell);
    if (percent > 99u) power.add(kSmall0 + 1u);
    if (percent > 9u) power.two(kSmall0, percent % 100u); else power.add(kSmall0 + percent);
    power.add(kPercent);
    if (charging) power.add(kBoltCut);
    put(c, s, p, power, p.battery, minute, static_cast<int32_t>(percent));
}

}  // namespace opd2515_aod
#endif
