// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-face-text.h: draws the text of the always-on display's clock with the system's own font (CoreText) for opd-face.h, and writes the date as the
// system does. Runs on the tablet, in a process of its own: opd-tuned starts itself as
// `opd-tuned face <style 1|2> <0|1: Chinese> <0|1: 24 hours>`.
#pragma once
#include "opd-face.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <stdio.h>

typedef struct { int chinese; OpdFont kind; double size; CTFontRef font; } OpdPen;   // the font used last

// The system font in one of the four forms, NULL = there is none.
static CTFontRef opdFont(OpdPen *pen, OpdFont kind, double size) {
    if (pen->font && pen->kind == kind && pen->size == size) return pen->font;
    if (pen->font) CFRelease(pen->font);
    pen->font = NULL;
    pen->kind = kind;
    pen->size = size;
    const CTFontRef base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, pen->chinese ? CFSTR("zh-Hans") : CFSTR("en"));
    if (!base) return NULL;
    const double weights[] = { [kOpdFontBold] = 0.3, [kOpdFontThin] = -0.6, [kOpdFontStrong] = 0.3, [kOpdFontPlain] = 0.0 };   // semibold, thin, semibold, regular
    const int type = kNumberSpacingType, spacing = kind == kOpdFontThin ? kMonospacedNumbersSelector : kProportionalNumbersSelector;
    const CFNumberRef weight = CFNumberCreate(NULL, kCFNumberDoubleType, &weights[kind]), t = CFNumberCreate(NULL, kCFNumberIntType, &type), v = CFNumberCreate(NULL, kCFNumberIntType, &spacing);
    const void *traitKey[] = { kCTFontWeightTrait }, *traitValue[] = { weight }, *featureKeys[] = { kCTFontFeatureTypeIdentifierKey, kCTFontFeatureSelectorIdentifierKey }, *featureValues[] = { t, v };
    const CFDictionaryRef traits = CFDictionaryCreate(NULL, traitKey, traitValue, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CFDictionaryRef feature = CFDictionaryCreate(NULL, featureKeys, featureValues, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CFArrayRef features = CFArrayCreate(NULL, (const void **)&feature, 1, &kCFTypeArrayCallBacks);
    const void *keys[] = { kCTFontTraitsAttribute, kCTFontFeatureSettingsAttribute }, *values[] = { traits, features };
    const CFDictionaryRef all = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CTFontDescriptorRef change = CTFontDescriptorCreateWithAttributes(all);
    pen->font = CTFontCreateCopyWithAttributes(base, size, NULL, change);
    const CFTypeRef done[] = { base, weight, t, v, traits, feature, features, all, change };
    for (size_t i = 0; i < sizeof(done) / sizeof(done[0]); ++i) if (done[i]) CFRelease(done[i]);
    return pen->font;
}

static CTLineRef opdLine(OpdPen *pen, OpdFont kind, double size, const char *text) {
    const CTFontRef font = opdFont(pen, kind, size);
    const CFStringRef string = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
    CTLineRef line = NULL;
    if (font && string) {
        const void *keys[] = { kCTFontAttributeName, kCTForegroundColorFromContextAttributeName, kCTLanguageAttributeName };
        const void *values[] = { font, kCFBooleanTrue, pen->chinese ? CFSTR("zh-Hans") : CFSTR("en") };
        const CFDictionaryRef how = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const CFAttributedStringRef styled = CFAttributedStringCreate(NULL, string, how);
        line = CTLineCreateWithAttributedString(styled);
        CFRelease(styled);
        CFRelease(how);
    }
    if (string) CFRelease(string);
    return line;
}

static double opdWidth(void *who, OpdFont kind, double size, const char *text) {
    const CTLineRef line = opdLine((OpdPen *)who, kind, size, text);
    const double w = line ? CTLineGetTypographicBounds(line, NULL, NULL, NULL) : 0;
    if (line) CFRelease(line);
    return w;
}

// Draws the runs of the line, or only the character at `part` with its pen at x. How far the pen goes; below 0 = a character has no picture.
static double opdDrawLine(CTLineRef line, int part, CGContextRef to, double x, double y) {
    const CFArrayRef runs = CTLineGetGlyphRuns(line);
    double advance = part < 0 ? CTLineGetTypographicBounds(line, NULL, NULL, NULL) : -1;
    for (CFIndex i = 0; i < CFArrayGetCount(runs); ++i) {
        const CTRunRef run = (CTRunRef)CFArrayGetValueAtIndex(runs, i);
        const CTFontRef font = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        const CFStringRef name = CTFontCopyPostScriptName(font);
        const int none = !name || CFStringHasPrefix(name, CFSTR("LastResort")) || CFStringHasPrefix(name, CFSTR(".LastResort"));
        if (name) CFRelease(name);
        if (none) return -1;
        for (CFIndex k = 0; k < CTRunGetGlyphCount(run); ++k) {
            CGGlyph glyph = 0;
            CGPoint at = CGPointZero;
            CGSize step = CGSizeZero;
            CFIndex index = 0;
            CTRunGetGlyphs(run, CFRangeMake(k, 1), &glyph);
            CTRunGetPositions(run, CFRangeMake(k, 1), &at);
            CTRunGetAdvances(run, CFRangeMake(k, 1), &step);
            CTRunGetStringIndices(run, CFRangeMake(k, 1), &index);
            if (glyph == 0) return -1;
            if (part >= 0 && index != part) continue;
            if (part >= 0) advance = step.width;
            const CGPoint pen = CGPointMake(x + (part >= 0 ? 0 : at.x), y + at.y);
            CTFontDrawGlyphs(font, &glyph, &pen, 1, to);
        }
    }
    return advance;
}

static int opdInk(void *who, OpdFont kind, double size, const char *text, int part, OpdInk *out) {
    const CTLineRef line = opdLine((OpdPen *)who, kind, size, text);
    if (!line) return -1;
    // Half a size of room around it: some characters reach out of their field.
    const int room = (int)ceil(size / 2), wide = (int)ceil(CTLineGetTypographicBounds(line, NULL, NULL, NULL)) + 2 * room, base = (int)ceil(size * 1.3), high = (int)ceil(size * 1.8);
    uint8_t *px = wide > 0 && wide < 8192 && high < 4096 ? (uint8_t *)calloc((size_t)wide, (size_t)high) : NULL;
    const CGColorSpaceRef grey = CGColorSpaceCreateDeviceGray();
    const CGContextRef c = px ? CGBitmapContextCreate(px, (size_t)wide, (size_t)high, 8, (size_t)wide, grey, (CGBitmapInfo)kCGImageAlphaNone) : NULL;
    if (c) {
        CGContextSetGrayFillColor(c, 1, 1);
        CGContextSetShouldAntialias(c, true);
        CGContextSetShouldSmoothFonts(c, false);   // the thickening for coarse screens
        CGContextSetTextMatrix(c, CGAffineTransformIdentity);
        out->advance = opdDrawLine(line, part, c, room, high - base);
        CGContextFlush(c);
        CGContextRelease(c);
    }
    CGColorSpaceRelease(grey);
    CFRelease(line);
    int x0 = wide, y0 = high, x1 = 0, y1 = 0;
    for (int y = 0; c && y < high; ++y) for (int x = 0; x < wide; ++x) {
        if (px[(size_t)y * (size_t)wide + (size_t)x] == 0) continue;
        if (x < x0) x0 = x;
        if (x >= x1) x1 = x + 1;
        if (y < y0) y0 = y;
        y1 = y + 1;
    }
    if (!c || out->advance < 0 || x0 >= x1) { free(px); return -1; }
    out->w = x1 - x0;
    out->h = y1 - y0;
    out->left = x0 - room;
    out->top = y0 - base;
    for (int y = 0; y < out->h; ++y) memmove(px + (size_t)y * (size_t)out->w, px + (size_t)(y0 + y) * (size_t)wide + (size_t)x0, (size_t)out->w);
    out->px = px;
    return 0;
}

// "12月26日 星期六" and "Saturday, December 26", or the short form of style 2: "12月26日 周六" and "Sat, Dec 26".
static int opdDay(void *who, int style, long day, char *text, size_t size) {
    const int chinese = ((const OpdPen *)who)->chinese;
    CFLocaleRef locale = CFLocaleCopyCurrent();   // of root, who draws: the user's own region is not known here
    const CFStringRef language = locale ? (CFStringRef)CFLocaleGetValue(locale, kCFLocaleLanguageCode) : NULL;
    if (chinese || !language || !CFEqual(language, CFSTR("en"))) {
        if (locale) CFRelease(locale);
        locale = CFLocaleCreate(NULL, chinese ? CFSTR("zh_CN") : CFSTR("en_US"));
    }
    const CFStringRef form = chinese ? (style == 1 ? CFSTR("M月d日 EEEE") : CFSTR("M月d日 EEE")) : CFDateFormatterCreateDateFormatFromTemplate(NULL, style == 1 ? CFSTR("MMMMdEEEE") : CFSTR("MMMdEEE"), 0, locale);
    const CFDateFormatterRef f = CFDateFormatterCreate(NULL, locale, kCFDateFormatterNoStyle, kCFDateFormatterNoStyle);
    const CFTimeZoneRef utc = CFTimeZoneCreateWithTimeIntervalFromGMT(NULL, 0);   // `day` is a day of the calendar, at noon in no zone
    CFStringRef s = NULL;
    if (f && form && utc) {
        CFDateFormatterSetFormat(f, form);
        CFDateFormatterSetProperty(f, kCFDateFormatterTimeZone, utc);
        s = CFDateFormatterCreateStringWithAbsoluteTime(NULL, f, day * 86400.0 + 43200 - kCFAbsoluteTimeIntervalSince1970);
    }
    const int good = s && CFStringGetCString(s, text, (CFIndex)size, kCFStringEncodingUTF8);
    if (s) CFRelease(s);
    if (utc) CFRelease(utc);
    if (f) CFRelease(f);
    if (form) CFRelease(form);
    if (locale) CFRelease(locale);
    return good ? 0 : -1;
}

// The sheet of a style, with the date lines from today on and the time zone. hand: gives it to the driver, 0 = taken.
static int opdFace(int style, int chinese, int h24, int (*hand)(const OpdSheet *)) {
    OpdPen pen = { chinese, kOpdFontPlain, 0, NULL };
    const OpdDraw draw = { &pen, opdInk, opdWidth, opdDay };
    const time_t now = time(NULL);
    const OpdZone zone = opdZone(now);
    OpdSheet *s = opdSheet(&draw, style, zone, h24, opdToday(now, zone.offset), 7);
    const int rc = s ? hand(s) : -1;
    printf("always-on clock, style %d: %u bytes, %ld s from UTC%s\n", style, s ? s->size : 0u, zone.offset, !s ? ": NOT DRAWN" : rc == 0 ? "" : ": REFUSED");
    free(s);
    if (pen.font) CFRelease(pen.font);
    return rc;
}
