// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-face.h: the look of the always-on display's clock. It makes the sheet that the driver puts together every minute (what is in it and how it
// is checked: board/opd2515/package/Opd2515AodFace.h): two styles, each with a design of its own for landscape and for portrait.
//
// How text is drawn is left to the caller: opd-face-text.h does it with the system's font on the tablet, the host test with a font of its own.
// Host test: tests/aod_face_host_test.cpp.
#pragma once
#include "opd-clock.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---- The sheet, as the driver reads it ----
enum { kOpdTime = 0, kOpdColon = 10, kOpdSmall = 11, kOpdPercent = 21, kOpdBolt = 22, kOpdShell = 23, kOpdFill = 24, kOpdDate = 25, kOpdDaysMost = 8,
       kOpdCuts = kOpdDate + kOpdDaysMost };
#define OPD_SHEET_MAGIC 0x46444f41u
#define OPD_SHEET_MOST  (1u << 20)
typedef struct { uint32_t at; uint16_t w, h; int16_t left, top, advance; uint16_t spare; } OpdCut;
typedef struct { int16_t x, y; uint16_t align, level; } OpdSpot;   // from the middle of the screen, from its top; 0 the middle, 1 the left, 2 the right end is at x
typedef struct {
    uint16_t rows, below;
    int16_t track, kern[10][10];
    uint16_t spare;
    OpdSpot hours, minutes, date, battery;
    OpdCut cuts[kOpdCuts];
} OpdPlan;
typedef struct {
    uint32_t magic, version, size, days;
    int32_t firstDay, offset, after;
    uint32_t h24;
    int64_t change;
    OpdPlan plans[2];   // landscape, portrait
} OpdSheet;

// ---- What the caller draws ----
typedef enum { kOpdFontBold, kOpdFontThin, kOpdFontStrong, kOpdFontPlain } OpdFont;   // semibold digits; thin digits, all as wide as each other; semibold text; text
typedef struct { uint8_t *px; int w, h, left, top; double advance; } OpdInk;       // px from malloc, 0 to 255; left and top from the pen on the baseline
typedef struct {
    void *who;
    // `text`, or of it only the character `part` (0 and up) as it looks between its neighbours; cut to what is not black. 0 = done.
    int (*ink)(void *who, OpdFont font, double size, const char *text, int part, OpdInk *out);
    double (*width)(void *who, OpdFont font, double size, const char *text);
    int (*day)(void *who, int style, long day, char *text, size_t size);   // the date line of a day since 1970
} OpdDraw;

// ---- The designs ----
// Sizes are those of the font, in pixels of the screen (344 to an inch, so a point of an iPad is about 2.1 of them); places are baselines.
typedef struct {
    OpdFont font, dateFont;
    int rows;
    double time, tight;        // tight: how much closer the digits stand than the font wants, in thousandths of its size
    double date, small;
    int below;                 // the battery is shown up to this charge
    OpdSpot hoursAt, minutesAt, dateAt, batteryAt;
} OpdDesign;
static const OpdDesign opdDesigns[2][2] = {
    // Like the lock screen of iPadOS: the date above a large clock, in the upper third. The battery at the lower edge, only when it charges or runs low.
    { { kOpdFontBold, kOpdFontStrong, 1, 336, 18, 62, 40, 20, { 0, 482, 0, 255 }, { 0, 482, 0, 255 }, { 0, 184, 0, 225 }, { 0, 1596, 0, 190 } },
      { kOpdFontBold, kOpdFontStrong, 1, 352, 18, 66, 42, 20, { 0, 664, 0, 255 }, { 0, 664, 0, 255 }, { 0, 350, 0, 225 }, { 0, 2420, 0, 190 } } },
    // Like the clock of ColorOS: hours above minutes in thin digits, then the date and the battery.
    { { kOpdFontThin, kOpdFontPlain, 2, 540, 30, 60, 42, 100, { 0, 640, 0, 255 }, { 0, 1090, 0, 255 }, { 0, 1258, 0, 215 }, { 0, 1356, 0, 190 } },
      { kOpdFontThin, kOpdFontPlain, 2, 600, 30, 66, 44, 100, { 0, 900, 0, 255 }, { 0, 1400, 0, 255 }, { 0, 1586, 0, 215 }, { 0, 1690, 0, 190 } } },
};

// ---- Shapes: the battery and the bolt, without any font ----
typedef struct { double x0, y0, x1, y1, r; } OpdRound;
static inline int opdIn(OpdRound b, double x, double y) {
    if (x < b.x0 || x > b.x1 || y < b.y0 || y > b.y1) return 0;
    const double dx = x < b.x0 + b.r ? b.x0 + b.r - x : x > b.x1 - b.r ? x - b.x1 + b.r : 0, dy = y < b.y0 + b.r ? b.y0 + b.r - y : y > b.y1 - b.r ? y - b.y1 + b.r : 0;
    return dx * dx + dy * dy <= b.r * b.r;
}
static inline int opdInBolt(double x, double y) {   // in a field of 1 by 1
    static const double p[6][2] = { { .64, 0 }, { .06, .58 }, { .44, .58 }, { .34, 1 }, { .94, .40 }, { .55, .40 } };
    int in = 0;
    for (int i = 0, j = 5; i < 6; j = i++)
        if ((p[i][1] > y) != (p[j][1] > y) && x < (p[j][0] - p[i][0]) * (y - p[i][1]) / (p[j][1] - p[i][1]) + p[i][0]) in = !in;
    return in;
}
// high: of the battery, standing on the baseline.
static inline int opdShape(int what, double high, OpdInk *out) {
    const double wide = high * 2.05, line = high * .085, gap = high * .085, pole = high * .11;
    const OpdRound body = { 0, 0, wide, high, high * .31 }, hollow = { line, line, wide - line, high - line, high * .31 - line };
    const OpdRound knob = { wide - high * .3 + pole * 1.55, high * .33, wide + pole * 1.55, high * .67, high * .17 };
    const double in = line + gap, room = high - 2 * in;
    const OpdRound charge = { 0, 0, wide - 2 * in, room, high * .31 - in };
    const double w = what == kOpdShell ? wide + pole * 1.55 : what == kOpdFill ? charge.x1 : high * .62, h = what == kOpdFill ? room : high * (what == kOpdBolt ? 1.06 : 1);
    out->w = (int)ceil(w);
    out->h = (int)ceil(h);
    out->px = (uint8_t *)malloc((size_t)out->w * (size_t)out->h);
    if (!out->px) return -1;
    for (int y = 0; y < out->h; ++y) for (int x = 0; x < out->w; ++x) {
        int n = 0;
        for (int k = 0; k < 64; ++k) {
            const double px = x + (k % 8 + .5) / 8, py = y + (k / 8 + .5) / 8;   // NOLINT: whole numbers wanted
            if (what == kOpdShell) n += (opdIn(body, px, py) && !opdIn(hollow, px, py)) || (px > wide + pole * .75 && opdIn(knob, px, py));
            else if (what == kOpdFill) n += opdIn(charge, px, py);
            else n += opdInBolt(px / w, py / h);
        }
        out->px[y * out->w + x] = (uint8_t)(n * 255 / 64);
    }
    out->left = what == kOpdFill ? (int)lround(in) : what == kOpdBolt ? (int)lround(high * .30) : 0;
    out->top = (int)lround(-high + (what == kOpdFill ? in : what == kOpdBolt ? high * -.03 : 0));
    out->advance = what == kOpdShell ? w + high * .36 : what == kOpdBolt ? out->left + w : 0;
    return 0;
}

// ---- The sheet ----
typedef struct { uint8_t *data; size_t size, room; } OpdBuild;
// Row by row; 0 and 255 are followed by how many more of them come. A clock has hardly anything else: a tenth of the size.
static inline int opdPack(OpdBuild *b, const uint8_t *px, int w, int h) {
    for (int y = 0; y < h; ++y) for (int x = 0, n; x < w; x += n) {
        const uint8_t v = px[(size_t)y * (size_t)w + (size_t)x];
        for (n = 1; (v == 0 || v == 255) && n < 256 && x + n < w && px[(size_t)y * (size_t)w + (size_t)(x + n)] == v;) ++n;
        if (b->room - b->size < 2) return -1;
        b->data[b->size++] = v;
        if (v == 0 || v == 255) b->data[b->size++] = (uint8_t)(n - 1);
    }
    return 0;
}
static inline int opdAdd(OpdBuild *b, OpdCut *cut, OpdInk *ink) {
    int good = ink->px && ink->w > 0 && ink->h > 0 && ink->w <= 2048 && ink->h <= 1024 && fabs(ink->advance) < 4096 && abs(ink->left) < 4096 && abs(ink->top) < 4096;
    if (good) {
        const OpdCut c = { (uint32_t)b->size, (uint16_t)ink->w, (uint16_t)ink->h, (int16_t)ink->left, (int16_t)ink->top, (int16_t)lround(ink->advance), 0 };
        *cut = c;
        good = opdPack(b, ink->px, ink->w, ink->h) == 0;
    }
    free(ink->px);
    ink->px = NULL;
    return good ? 0 : -1;
}
static inline int opdText(OpdBuild *b, const OpdDraw *d, OpdCut *cut, OpdFont font, double size, const char *text, int part) {
    OpdInk ink = { NULL, 0, 0, 0, 0, 0 };
    return d->ink(d->who, font, size, text, part, &ink) == 0 ? opdAdd(b, cut, &ink) : (free(ink.px), -1);
}
static inline int opdPlan(OpdBuild *b, const OpdDraw *d, OpdPlan *p, const OpdDesign *k, int style, long firstDay, int days) {
    int bad = 0;
    char text[96] = "0";
    p->rows = (uint16_t)k->rows;
    p->below = (uint16_t)k->below;
    p->track = (int16_t)lround(-k->time * k->tight / 1000);
    p->hours = k->hoursAt;
    p->minutes = k->minutesAt;
    p->date = k->dateAt;
    p->battery = k->batteryAt;
    double one[10];
    for (int i = 0; i < 10 && !bad; ++i) {
        text[0] = (char)('0' + i);
        text[1] = 0;
        bad |= opdText(b, d, &p->cuts[kOpdTime + i], k->font, k->time, text, -1);
        bad |= opdText(b, d, &p->cuts[kOpdSmall + i], kOpdFontPlain, k->small, text, -1);
        one[i] = d->width(d->who, k->font, k->time, text);
    }
    for (int i = 0; i < 100 && !bad; ++i) {
        const char pair[3] = { (char)('0' + i / 10), (char)('0' + i % 10), 0 };
        p->kern[i / 10][i % 10] = (int16_t)lround(d->width(d->who, k->font, k->time, pair) - one[i / 10] - one[i % 10]);
    }
    if (!bad) bad |= opdText(b, d, &p->cuts[kOpdColon], k->font, k->time, "0:0", 1);   // between digits it stands higher than on its own
    if (!bad) bad |= opdText(b, d, &p->cuts[kOpdPercent], kOpdFontPlain, k->small, "%", -1);
    for (int what = kOpdBolt; what <= kOpdFill && !bad; ++what) {
        OpdInk ink = { NULL, 0, 0, 0, 0, 0 };
        bad |= opdShape(what, k->small * .74, &ink) == 0 ? opdAdd(b, &p->cuts[what], &ink) : -1;
    }
    for (int i = 0; i < days && !bad; ++i) {
        bad |= d->day(d->who, style, firstDay + i, text, sizeof(text));
        if (!bad) bad |= opdText(b, d, &p->cuts[kOpdDate + i], k->dateFont, k->date, text, -1);
    }
    return bad;
}
// The sheet of style 1 or 2 with the date lines of `days` days, from malloc; NULL = something could not be drawn.
static inline OpdSheet *opdSheet(const OpdDraw *d, int style, OpdZone zone, int h24, long firstDay, int days) {
    if (style < 1 || style > 2 || days < 1 || days > kOpdDaysMost) return NULL;
    OpdBuild b = { (uint8_t *)calloc(1, OPD_SHEET_MOST), sizeof(OpdSheet), OPD_SHEET_MOST };
    if (!b.data) return NULL;
    OpdSheet *s = (OpdSheet *)(void *)b.data;
    int bad = 0;
    for (int i = 0; i < 2 && !bad; ++i) bad = opdPlan(&b, d, &s->plans[i], &opdDesigns[style - 1][i], style, firstDay, days);
    if (bad) { free(b.data); return NULL; }
    s->magic = OPD_SHEET_MAGIC;
    s->version = 1;
    s->size = (uint32_t)b.size;
    s->days = (uint32_t)days;
    s->firstDay = (int32_t)firstDay;
    s->offset = (int32_t)zone.offset;
    s->after = (int32_t)zone.after;
    s->h24 = h24 != 0;
    s->change = zone.change;
    return s;
}
