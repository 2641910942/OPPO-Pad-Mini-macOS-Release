// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test for the wide modes of the USB-C screen (Opd2515DpWide.h).
//
// Expected values come from outside this code: CTA-861 and VESA CVT timings, EDID bytes as real monitors send them, the clock table and
// device tree of the stock kernel, register numbers of the stock display driver, the transfer units its calculation gives, and, for one
// mixer, the register sequence this port used before two were possible.
#include "Opd2515DpWide.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

using namespace opd2515_dpwide;
using namespace opd2515_dp;

namespace {

constexpr uint32_t kMdp = 337000u;      // the display clock as read on the tablet, "LOW" in the stock table
constexpr Limits kOffLim = { kOff, 0u }, kAutoLim = { kAuto, kMdp };

DpTimingMode mode(uint32_t khz, uint16_t w, uint16_t hfp, uint16_t hsw, uint16_t hbp, uint16_t h, uint16_t vfp, uint16_t vsw, uint16_t vbp) {
    DpTimingMode m = {};
    m.pclkKhz = khz;
    m.hdisplay = w; m.hfp = hfp; m.hsync = hsw; m.hbp = hbp;
    m.vdisplay = h; m.vfp = vfp; m.vsync = vsw; m.vbp = vbp;
    const uint64_t frame = uint64_t(w + hfp + hsw + hbp) * (h + vfp + vsw + vbp);
    m.vrefreshMhz = uint32_t((uint64_t(khz) * 1000000ULL + frame / 2) / frame);
    return m;
}

const DpTimingMode k4k60    = mode(594000, 3840, 176, 88, 296, 2160, 8, 10, 72);    // CTA-861 VIC 97
const DpTimingMode k4k60rb  = mode(533250, 3840, 48, 32, 80, 2160, 3, 5, 54);       // CVT reduced blanking
const DpTimingMode k4k75rb  = mode(671250, 3840, 48, 32, 80, 2160, 3, 5, 69);
const DpTimingMode k4k30    = mode(297000, 3840, 176, 88, 296, 2160, 8, 10, 72);    // VIC 95
const DpTimingMode kUw60    = mode(319750, 3440, 48, 32, 80, 1440, 3, 10, 28);
const DpTimingMode k1600p   = mode(395000, 3840, 48, 32, 80, 1600, 3, 10, 33);
const DpTimingMode kDual    = mode(469000, 5120, 48, 32, 80, 1440, 3, 10, 28);
const DpTimingMode k1440p60 = mode(241500, 2560, 48, 32, 80, 1440, 3, 5, 33);
const DpTimingMode k1440p75 = mode(304250, 2560, 48, 32, 80, 1440, 3, 5, 43);
const DpTimingMode k1440p120 = mode(497750, 2560, 48, 32, 80, 1440, 3, 5, 77);
const DpTimingMode k1440p144 = mode(585000, 2560, 8, 32, 40, 1440, 85, 8, 6);
const DpTimingMode k1080p60 = mode(148500, 1920, 88, 44, 148, 1080, 4, 5, 36);      // VIC 16
const DpTimingMode k1080p144 = mode(342500, 1920, 48, 32, 80, 1080, 3, 5, 56);

void testClocks() {
    // PLL at 19.2 MHz x (52 + 0xa800/65536) = 1011 MHz, divided by 3
    assert(mdpClockKhz(0x34u, 0xa800u, 0x105u) == 337000u);
    assert(mdpClockKhz(0x480034u, 0xa800u, 0x105u) == 337000u);     // calibration bits above the integer do not count
    assert(mdpClockKhz(0x34u, 0xa800u, 0x005u) == 0u);              // running from the crystal
    assert(mdpClockKhz(0x34u, 0xa800u, 0x405u) == 0u);              // running from the other PLL
    assert(mdpClockKhz(0u, 0u, 0x105u) == 0u);
    assert(mdpClockKhz(~0u, ~0u, ~0u) == 0u);                       // unpowered block

    assert(planMode(k4k60, kAutoLim).mixerKhz == 311850u);          // 594 MHz / 2 x 1.05
    assert(mixerClockKhz(k1440p60, 2560u) == 238659u);              // 241.5 MHz x 2560 / 2720 x 1.05
    assert(pipeKBps(k4k60, 1920u) == 1036800u);                     // 1920 x 2250 lines x 60 x 4 bytes
    assert(planMode(k4k60, kAutoLim).busKBps == 2488320u);          // two of them and a fifth
    // 35 lines are loaded before a frame. 1440p144 has 99 lines of blanking, so that costs nothing; DMT 1680x1050 has 30 and needs a sixth more
    assert(pipeKBps(k1440p144, 1280u) == 1134545u);
    assert(pipeKBps(mode(119000, 1680, 48, 32, 80, 1050, 3, 6, 21), 1680u) == 507042u);
}

void testOffIsAsBefore() {
    const DpTimingMode all[] = { k4k60, k4k60rb, k4k30, kUw60, k1600p, k1440p60, k1440p75, k1440p120, k1440p144, k1080p60, k1080p144 };
    const uint8_t rates[] = { kRateHbr2, kRateHbr3 };
    EdidSummary e = {};
    e.valid = true;
    for (const DpTimingMode &m : all) e.modes[e.modeCount++] = m;
    e.modes[0].preferred = 1u;
    for (uint8_t bw : rates) for (uint8_t ln = 2u; ln <= 4u; ln += 2u) {
        for (const DpTimingMode &m : all) {
            assert((checkMode(m, e, bw, ln, 0u, kOffLim) == kFits) == dpModeFitsAll(m, e, bw, ln, 2560u, 0u));
            const Plan p = planMode(m, kOffLim);
            assert(p.mixers == 1u && !p.wideBus && p.pixelKhz == m.pclkKhz && (p.why == kFits) == (m.hdisplay <= 2560u));
        }
        assert(pickBest(e, bw, ln, 0u, kOffLim) == pickBestDpMode(e, bw, ln, 2560u, 0u));
    }
    // An unreadable display clock is no reason to guess: nothing wider than before
    const Limits blind = { kAuto, 0u };
    assert(planMode(k4k60, blind).why == kWidth && planMode(k1080p60, blind).mixers == 1u);
    assert(planMode(k4k60, { 9u, kMdp }).why == kWidth);
}

void expectPlan(const DpTimingMode &m, uint32_t level, uint32_t mixers, bool bus, uint32_t pixelKhz) {
    const Plan p = planMode(m, { level, kMdp });
    assert(p.why == kFits && p.mixers == mixers && p.wideBus == bus && p.pixelKhz == pixelKhz);
}

void testPlans() {
    // What one mixer carries stays on the path of before
    expectPlan(k1080p60, kAuto, 1u, false, 148500u);
    expectPlan(k1080p144, kAuto, 1u, false, 342500u);
    expectPlan(k1440p60, kAuto, 1u, false, 241500u);
    expectPlan(k1440p75, kAuto, 1u, false, 304250u);
    // The rest gets two, and two pixels per clock
    expectPlan(k4k60, kAuto, 2u, true, 297000u);
    expectPlan(k4k60rb, kAuto, 2u, true, 266625u);
    expectPlan(k4k30, kAuto, 2u, true, 148500u);
    expectPlan(kUw60, kAuto, 2u, true, 159875u);
    expectPlan(k1600p, kAuto, 2u, true, 197500u);
    expectPlan(kDual, kAuto, 2u, true, 234500u);
    expectPlan(k1440p120, kAuto, 2u, true, 248875u);
    expectPlan(k1440p144, kAuto, 2u, true, 292500u);
    // Tests with an ordinary screen: one new thing at a time
    expectPlan(k1080p60, kTestMixers, 2u, false, 148500u);
    expectPlan(k1080p60, kTestBus, 1u, true, 74250u);
    expectPlan(k1080p60, kTestBoth, 2u, true, 74250u);

    // 4K at 75 Hz needs 352 MHz of display clock; at the stock driver's next step, 417 MHz, it would do
    assert(planMode(k4k75rb, kAutoLim).why == kMixerClock);
    assert(planMode(k4k75rb, { kAuto, 417000u }).why == kFits);
    DpTimingMode m = k4k60;
    m.hdisplay = 5122u;
    assert(planMode(m, { kAuto, 650000u }).why == kWidth || planMode(m, { kAuto, 650000u }).why == kOdd);
    m.hdisplay = 5124u;
    assert(planMode(m, { kAuto, 650000u }).why == kWidth);
    m = k4k60;
    m.pclkKhz = 1400000u;
    assert(planMode(m, { kAuto, 1000000u }).why == kPixelClock);
    m = k4k60;
    m.hbp += 1u;                                                    // cannot be halved
    assert(planMode(m, kAutoLim).why == kOdd);
    m = k1080p60;
    m.hdisplay = 1366u; m.hfp = 70u; m.hsync = 143u; m.hbp = 213u;  // DMT 1366x768 has an odd sync: the tests leave it alone
    expectPlan(m, kTestBoth, 1u, false, 148500u);

    // Link: 4K60 with 8 bits a colour needs four lanes; reduced blanking just fits two at the highest rate
    const EdidSummary e = {};
    assert(checkMode(k4k60, e, kRateHbr2, 4u, 0u, kAutoLim) == kFits);
    assert(checkMode(k4k60, e, kRateHbr3, 4u, 0u, kAutoLim) == kFits);
    assert(checkMode(k4k60, e, kRateHbr3, 2u, 0u, kAutoLim) == kLink);
    assert(checkMode(k4k60rb, e, kRateHbr3, 2u, 0u, kAutoLim) == kFits);
    assert(checkMode(k4k60rb, e, kRateHbr2, 2u, 0u, kAutoLim) == kLink);
    assert(checkMode(k4k30, e, kRateHbr2, 2u, 0u, kAutoLim) == kFits);
    assert(checkMode(kUw60, e, kRateHbr2, 2u, 0u, kAutoLim) == kFits);
    assert(checkMode(k4k60, e, kRateHbr2, 4u, 300000u, kAutoLim) == kLink);     // an HDMI 1.4 converter
    assert(checkMode(k4k60, e, kRateHbr2, 4u, 600000u, kAutoLim) == kFits);
    m = k4k60;
    m.vdisplay = 2400u;                                             // 36 MiB, a picture's window has 32
    assert(checkMode(m, e, kRateHbr3, 4u, 0u, kAutoLim) == kLink);
}

void testLinkValues() {
    // Transfer units: { mode, rate, lanes, tu, valid, delay }, no moderation, from the stock driver's calculation
    const struct { const DpTimingMode *m; uint8_t bw, ln; uint32_t tu, vb, delay; } plain[] = {
        { &k4k60, kRateHbr2, 4u, 39u, 33u, 11u }, { &k4k60, kRateHbr3, 4u, 39u, 22u, 24u },
        { &k4k30, kRateHbr2, 2u, 39u, 33u, 15u }, { &k4k30, kRateHbr3, 2u, 39u, 22u, 29u }, { &k4k30, kRateHbr3, 4u, 39u, 11u, 40u },
    };
    for (const auto &r : plain) {
        const DpTuResult t = wideTu(*r.m, r.bw, r.ln);
        assert(t.tuReg == r.tu && t.validBoundary == (r.vb | (r.delay << 16)) && t.validBoundary2 == 0u);
    }
    const DpTuResult rb = wideTu(k4k60rb, kRateHbr3, 2u);           // 32 symbols of 32, three times, then 31 twice: 98.75 %
    assert(rb.tuReg == 31u && rb.validBoundary == (32u | (10u << 16)) && rb.validBoundary2 == (1u | (31u << 1) | (3u << 16) | (2u << 20)));
    // Every row sends at least what the mode needs, and at most half a percent more
    for (const DpTuRow &r : kWideTuRows) {
        const double need = r.pclkKhz * 24.0 / (findDpPllRate(r.bwCode)->linkKhz * 8.0 * r.lanes) * (r.tu + 1u);
        const double sent = double(r.up * r.vb + r.dn * r.lo) / (r.up + r.dn);
        assert(sent >= need - 1e-6 && sent <= need * 1.005 && r.vb == r.lo + 1u);
    }

    // The screen rebuilds the pixel clock from M/N: 594 of 540 and of 810 MHz, although our own clock runs at half
    const uint8_t rates[] = { kRateHbr2, kRateHbr3 };
    for (uint8_t bw : rates) {
        const DpPllRateCfg *rc = findDpPllRate(bw);
        const Pixel0Mnd half = solvePixel0Mnd(297000u, rc->vcoDivKhz);
        uint32_t m = 0u, n = 0u;
        computeDpMvidNvid(half.m, half.n, bw, true, &m, &n);
        assert(uint64_t(m) * rc->linkKhz == uint64_t(n) * 594000u);
    }

    // The interface at two pixels per clock: 2200 clocks a line, blanking in front of the picture
    const DpoIntfTiming t = computeDpoIntfTiming(3840, 176, 88, 296, 2160, 8, 10, 72, 0, 0, true);
    assert(t.hsync == ((2200u << 16) | 44u) && t.vper == 2200u * 2250u && t.vpw == 10u * 2200u && t.cfg2 == 0x11u);
    assert(t.dhctl == (((280u + 1920u - 1u) << 16) | 280u) && t.dvs == 90u * 2200u + 280u);

    // Test picture: the values of before for one pixel per clock, half the line for two
    const TpgTiming a = tpgTiming(k1080p60, false);
    assert(a.hsyncCtl == 0x0898002cu && a.vperiod == 2475000u && a.vpulse == 11000u && a.hctl == ((2111u << 16) | 192u));
    assert(a.vstart == 90392u && a.vend == 2466111u);
    const TpgTiming b = tpgTiming(k4k60, true);
    assert(b.hsyncCtl == ((2200u << 16) | 44u) && b.vperiod == 4950000u && b.hctl == ((2199u << 16) | 280u));

    uint32_t sum[4] = { 1u, 0u, 0u, 0u };
    const uint8_t raw[8] = { 0x05, 0x80, 0xff, 0xff, 0x07, 0x00, 0x00, 0x80 };
    assert(addSymbolErrors(raw, 4u, sum) == 3u && sum[0] == 6u && sum[1] == 0x7fffu && sum[2] == 0u && sum[3] == 0u);
    assert(addSymbolErrors(raw, 2u, sum) == 2u);
}

// ---- EDID ----
constexpr uint8_t kDtd4k60[18]   = { 0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 0xb0, 0x58, 0x8a, 0x00, 0x50, 0x1d, 0x74, 0x00, 0x00, 0x1e };
constexpr uint8_t kDtd4k60rb[18] = { 0x4d, 0xd0, 0x00, 0xa0, 0xf0, 0x70, 0x3e, 0x80, 0x30, 0x20, 0x35, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a };
constexpr uint8_t kDtdUw60[18]   = { 0xe7, 0x7c, 0x70, 0xa0, 0xd0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x3a, 0x00, 0x20, 0x4f, 0x31, 0x00, 0x00, 0x1a };

void seal(uint8_t *b) {
    uint8_t sum = 0u;
    for (int i = 0; i < 127; ++i) sum = uint8_t(sum + b[i]);
    b[127] = uint8_t(0u - sum);
}

struct Edid {
    uint8_t b[256] = {};
    explicit Edid(const uint8_t first[18]) {
        static const uint8_t head[] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x10, 0xac, 0x34, 0x12 };
        std::memcpy(b, head, sizeof(head));
        b[21] = 60; b[22] = 34;
        std::memcpy(b + 54, first, 18);
        for (int i = 1; i < 4; ++i) b[54 + 18 * i + 3] = 0x10;      // empty descriptors
        b[126] = 1;
        seal(b);
    }
    void cta(const std::vector<uint8_t> &data, const uint8_t *dtd) {
        std::memset(b + 128, 0, 128);
        b[128] = 0x02; b[129] = 0x03; b[130] = uint8_t(4u + data.size());
        for (size_t i = 0; i < data.size(); ++i) b[132 + i] = data[i];
        if (dtd) std::memcpy(b + 132 + data.size(), dtd, 18);
        seal(b + 128);
    }
    EdidSummary parse(uint8_t bw, uint8_t ln, Extras *x) const {
        EdidSummary s = {};
        parseEdidInto(b, sizeof(b), &s);
        *x = {};
        completeModes(b, sizeof(b), bw, ln, &s, x);
        return s;
    }
};

const DpTimingMode *find(const EdidSummary &s, uint32_t w, uint32_t h, uint32_t hz) {
    for (uint32_t i = 0u; i < s.modeCount; ++i) {
        const DpTimingMode &m = s.modes[i];
        if (m.hdisplay == w && m.vdisplay == h && (m.vrefreshMhz + 500u) / 1000u == hz) return &m;
    }
    return nullptr;
}

void testEdid() {
    Extras x = {};
    // A monitor that prefers 594 MHz and also lists reduced blanking
    Edid e(kDtd4k60);
    e.cta({}, kDtd4k60rb);
    EdidSummary s = e.parse(kRateHbr2, 4u, &x);
    assert(find(s, 3840, 2160, 60)->pclkKhz == 594000u && x.swapped == 0u);
    int i = pickBest(s, kRateHbr2, 4u, 0u, kAutoLim);
    assert(i >= 0 && s.modes[i].hdisplay == 3840u && pickMinRateIdxForMode(s.modes[i].pclkKhz, 3, 4u) == 2);   // four lanes at 5.4 Gbit/s
    // Behind a dock with USB 3 only the slower one fits, and it stays the preferred mode
    s = e.parse(kRateHbr3, 2u, &x);
    assert(find(s, 3840, 2160, 60)->pclkKhz == 533250u && x.swapped == 1u && find(s, 3840, 2160, 60)->preferred == 1u);
    i = pickBest(s, kRateHbr3, 2u, 0u, kAutoLim);
    assert(i >= 0 && s.modes[i].pclkKhz == 533250u && pickMinRateIdxForMode(533250u, 3, 2u) == 3);
    assert(pickBest(s, kRateHbr3, 2u, 0u, kOffLim) == -1);          // as before: nothing this wide

    // An HDMI screen: 4K at 30, 25, 24 Hz from the HDMI block, 340 MHz at most, 4K60 only as 4:2:0
    Edid h(kDtd4k60rb);
    h.cta({ 0x6e, 0x03, 0x0c, 0x00, 0x10, 0x00, 0xb8, 0x3c, 0x20, 0x00, 0x80, 0x01, 0x02, 0x03, 0x04, 0xe3, 0x0e, 0x61, 0x60, 0xe2, 0x0f, 0x03 }, nullptr);
    s = h.parse(kRateHbr2, 4u, &x);
    assert(find(s, 3840, 2160, 30)->pclkKhz == 297000u && find(s, 3840, 2160, 30)->hfp == 176u);
    assert(find(s, 3840, 2160, 25)->hfp == 1056u && find(s, 3840, 2160, 24)->hfp == 1276u);
    assert(x.tmdsKhz == 300000u && x.y420Only == 2u && x.y420Too == 2u && !find(s, 3840, 2160, 50));
    // The same with an HDMI 2.0 block, and wide modes in the video list
    h.cta({ 0x67, 0x03, 0x0c, 0x00, 0x10, 0x00, 0xb8, 0x3c, 0x67, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x00, 0x44, 0x5d, 0x6a, 0x5a, 0x5c }, nullptr);
    s = h.parse(kRateHbr2, 4u, &x);
    assert(x.tmdsKhz == 600000u && x.y420Only == 0u);
    assert(find(s, 3840, 2160, 24) && find(s, 3840, 2160, 50)->pclkKhz == 594000u);         // 93, 106
    assert(find(s, 2560, 1080, 60)->pclkKhz == 198000u && find(s, 2560, 1080, 120)->pclkKhz == 495000u);   // 90, 92

    // DisplayID: 3840x2160 at 60 Hz as type VII (1 kHz steps), 3440x1440 as type I (10 kHz steps)
    Edid d(kDtdUw60);
    uint8_t *b = d.b + 128;
    const uint8_t t7[20] = { 0x4f, 0x10, 0x09, 0x08, 0xff, 0x0e, 0x2f, 0x02, 0xaf, 0x80, 0x57, 0x00, 0x6f, 0x08, 0x59, 0x00, 0x07, 0x80, 0x09, 0x00 };
    const uint8_t t1[20] = { 0x4d, 0xd4, 0x00, 0x04, 0x6f, 0x0d, 0x9f, 0x00, 0x2f, 0x80, 0x1f, 0x00, 0x9f, 0x05, 0x45, 0x00, 0x02, 0x00, 0x09, 0x00 };
    std::memset(b, 0, 128);
    b[0] = 0x70; b[1] = 0x20; b[2] = 46;
    b[5] = 0x22; b[7] = 20; std::memcpy(b + 8, t7, 20);
    b[28] = 0x03; b[30] = 20; std::memcpy(b + 31, t1, 20);
    uint8_t dsum = 0u;
    for (uint32_t j = 1u; j < 5u + b[2]; ++j) dsum = uint8_t(dsum + b[j]);
    b[5u + b[2]] = uint8_t(0u - dsum);
    seal(b);
    s = d.parse(kRateHbr3, 4u, &x);
    const DpTimingMode *m = find(s, 3840, 2160, 60);
    assert(m && m->pclkKhz == 594000u && m->hfp == 176u && m->hsync == 88u && m->hbp == 296u && m->vfp == 8u && m->vsync == 10u && m->vbp == 72u && !m->hsyncNeg);
    m = find(s, 3440, 1440, 100);                                   // 543.5 MHz, 3600 x 1510
    assert(m && m->pclkKhz == 543500u && hTotal(*m) == 3600u && vTotal(*m) == 1510u && m->vsyncNeg == 1u);
    assert(find(s, 3440, 1440, 60)->preferred == 1u && x.added == 2u);

    // Broken input: a wrong checksum is counted and skipped, a length past the end reads nothing outside
    b[40] ^= 1u;
    s = d.parse(kRateHbr3, 4u, &x);
    assert(x.badBlocks == 1u && !find(s, 3840, 2160, 60));
    std::memset(b, 0xff, 128);
    b[0] = 0x70; b[2] = 121; seal(b);
    (void)d.parse(kRateHbr3, 4u, &x);
    std::memset(b, 0xff, 128);
    b[0] = 0x02; b[2] = 127; seal(b);
    (void)d.parse(kRateHbr3, 4u, &x);
}

// ---- Registers ----
struct FakeDisplay {
    std::map<uint32_t, uint32_t> reg;
    std::vector<std::pair<uint32_t, uint32_t>> wrote, rawWrote;
    uint32_t rd(uint32_t o) const { const auto i = reg.find(o); return i == reg.end() ? 0u : i->second; }
    void wr(uint32_t o, uint32_t v) { wrote.emplace_back(o, v); reg[o] = v; }
    void raw(uint32_t o, uint32_t v) { rawWrote.emplace_back(o, v); reg[o] = v; }
    FakeDisplay() {
        // the panel's first pipe as read on the tablet with the screen on
        reg[0x2c028] = 1; reg[0x2c02c] = 0xffff; reg[0x2c030] = 0xff00; reg[0x2c034] = 0x44556666; reg[0x2c038] = 0x00112233; reg[0x2d078] = 5;
        reg[0x124000] = 0x80000007; reg[0x12c000] = 7;
        for (uint32_t lm : { 0x124000u, 0x12c000u }) for (uint32_t s = 1; s <= 10; ++s) reg[lm + 0x44 + 0x30 * s] = 0xc0c0;
        reg[0x124000 + 0x44 + 0x60] = 0;                            // one layer left over
        reg[0x18e25c] = 0xf000f; reg[0x18e004] = 0x80000000;
    }
};

void testOneMixerAsBefore() {
    // The sequence of the driver before this change, 1920x1080 at 60 Hz, picture at 0x92000000
    const uint32_t size = (1080u << 16) | 1920u;
    const std::vector<std::pair<uint32_t, uint32_t>> before = {
        { 0x098010, 0 }, { 0x098028, 1 }, { 0x09802c, 0xffff }, { 0x098030, 0xff00 }, { 0x098034, 0x44556666 }, { 0x098038, 0x00112233 },
        { 0x099000, 0x000236ff }, { 0x099004, 0x03020001 }, { 0x099008, 0x80000000 }, { 0x099014, size }, { 0x099018, 0 }, { 0x09901c, size },
        { 0x099020, 0 }, { 0x099024, 0 }, { 0x099028, 0 }, { 0x099040, 0 }, { 0x099044, 0 }, { 0x09904c, 0x92000000 }, { 0x099050, 0 },
        { 0x099054, 0 }, { 0x099058, 0 }, { 0x09905c, 7680 }, { 0x099060, 0 }, { 0x099078, 5 },
        { 0x124000, 7 }, { 0x124004, size }, { 0x124014, 0xc0c0 }, { 0x12401c, 0 }, { 0x124020, 0 }, { 0x124040, 0x100 }, { 0x124044, 0xc000 },
        { 0x124048, 0x03ff0000 }, { 0x1240a4, 0xc0c0 },
        { 0x18e008, 0x0898002c }, { 0x18e00c, 2475000 }, { 0x18e014, 11000 }, { 0x18e03c, (2111u << 16) | 192u }, { 0x18e01c, 90392 },
        { 0x18e024, 2466111 }, { 0x18e040, (2111u << 16) | 192u }, { 0x18e02c, 90392 }, { 0x18e034, 2466391 }, { 0x18e044, 0 }, { 0x18e048, 0xff },
        { 0x18e04c, 0 }, { 0x18e050, 0 }, { 0x18e0a8, 3 }, { 0x18e004, 0x60000000 }, { 0x18e090, 0x213f }, { 0x18e060, 0x10 },
        { 0x18e064, (2111u << 16) | 192u }, { 0x18e068, 0 }, { 0x18e25c, 0xf0004 },
        { 0x021014, 0xf0000000 }, { 0x0210f4, 1 }, { 0x0210fc, 1 }, { 0x02112c, 1 }, { 0x021130, 0x10 },
    };
    const std::vector<std::pair<uint32_t, uint32_t>> flush = { { 0x021110, 1 }, { 0x021018, 0x80020c00 } };
    FakeDisplay d;
    const DpoIntfTiming t = computeDpoIntfTiming(1920, 88, 44, 148, 1080, 4, 5, 36, 0, 0, false);
    assert(setScreen(d, 1u, 1920u, 1080u, 0x92000000u, t));
    assert(d.wrote == before && d.rawWrote.empty());
    commit(d, 1u);
    assert(d.rawWrote == flush);

    d.rawWrote.clear();
    Part p[2] = {};
    assert(cutPicture({ 8, 4, 640, 480 }, { 100, 50, 640, 480 }, 1u, p));
    showPicture(d, 1u, p, 0x88000000u, 7680u);
    const std::vector<std::pair<uint32_t, uint32_t>> flip = {
        { 0x099014, (480u << 16) | 640u }, { 0x099018, (4u << 16) | 8u }, { 0x09901c, (480u << 16) | 640u }, { 0x099020, (50u << 16) | 100u },
        { 0x09904c, 0x88000000 }, { 0x09905c, 7680 }, { 0x021018, 0x800 },
    };
    assert(d.rawWrote == flip);
}

void testTwoMixers() {
    FakeDisplay d;
    const DpoIntfTiming t = computeDpoIntfTiming(3840, 176, 88, 296, 2160, 8, 10, 72, 0, 0, true);
    assert(setScreen(d, 2u, 3840u, 2160u, 0x92000000u, t));
    commit(d, 2u);
    const uint32_t half = (2160u << 16) | 1920u;
    // Pipes: the same picture, left and right half; the right one carries the order bit of the stock driver
    for (uint32_t r : { 0x099000u, 0x0a2000u }) {
        assert(d.rd(r + 0x14) == half && d.rd(r + 0x1c) == half && d.rd(r + 0x4c) == 0x92000000u && d.rd(r + 0x5c) == 15360u && d.rd(r) == 0x000236ffu);
    }
    assert(d.rd(0x099018) == 0u && d.rd(0x099020) == 0u && d.rd(0x099008) == 0x80000000u);
    assert(d.rd(0x0a2018) == 1920u && d.rd(0x0a2020) == 1920u && d.rd(0x0a2008) == 0x80000010u);
    assert(d.rd(0x0a1034) == 0x44556666u && d.rd(0x0a2078) == 5u);      // priorities like the panel's pipe
    // Mixers: half the width each, the second marked as the right one, both with pipe 0 left and pipe 1 right in one layer
    assert(d.rd(0x124004) == half && d.rd(0x12c004) == half);
    assert(d.rd(0x124000) == 7u && d.rd(0x12c000) == 0x80000007u);
    assert(d.rd(0x124044) == 0x0100u && d.rd(0x12c044) == 0x0100u && d.rd(0x1240a4) == 0xc0c0u);
    // 3D merge on, line interleave; the interface still listens to ping-pong 4, now two pixels per clock
    assert(d.rd(0x166004) == 3u && (d.rd(0x18e25c) & 0xfu) == 4u && d.rd(0x18e060) == 0x11u);
    // Controller 1: pipes 0 and 1, mixers 4 and 5, merge block 2, interface 0
    assert(d.rd(0x0210fc) == 3u && d.rd(0x02112c) == 3u && d.rd(0x021130) == 0x30u && d.rd(0x0210e4) == 4u && d.rd(0x0210f4) == 1u);
    const std::vector<std::pair<uint32_t, uint32_t>> flush = { { 0x021100, 4 }, { 0x021110, 1 }, { 0x021018, 0x80921c00 } };
    assert(d.rawWrote == flush);

    // Nothing of the panel is written: its pipes, mixers, ping-pongs, merge block, compressors, controller and interface
    const struct { uint32_t from, to; } panel[] = { { 0x20000, 0x21000 }, { 0x2c000, 0x3e000 }, { 0x104000, 0x114000 }, { 0x164000, 0x165000 },
                                                    { 0x182000, 0x184000 }, { 0x18f000, 0x190000 }, { 0x1000, 0x2000 } };
    for (const auto &w : d.wrote) for (const auto &a : panel) assert(w.first < a.from || w.first >= a.to);
    // Every register has a place in the list that puts the old values back, also when every layer of both mixers has to be cleared
    FakeDisplay full;
    for (auto &r : full.reg) if (r.second == 0xc0c0u) r.second = 0u;
    DpoIntfTiming early = t;
    early.fetch = 1u;
    assert(setScreen(full, 2u, 3840u, 2160u, 0x92000000u, early));
    std::map<uint32_t, int> once;
    for (const auto &w : full.wrote) once[w.first]++;
    assert(once.size() == 112u && once.size() <= kJournalCap);

    // A picture in the middle of the screen, cut on an even pixel; both halves change with one flush
    d.rawWrote.clear();
    Part p[2] = {};
    assert(cutPicture({ 0, 0, 1921, 1080 }, { 960, 540, 1921, 1080 }, 2u, p));
    assert(p[0].dst.x == 960u && p[0].dst.w == 960u && p[1].dst.x == 1920u && p[1].dst.w == 961u && p[1].src.x == 960u && p[1].src.w == 961u);
    showPicture(d, 2u, p, 0x8a000000u, 15360u);
    uint32_t flushes = 0u;
    for (const auto &w : d.rawWrote) flushes += w.first == 0x021018u;
    assert(flushes == 1u && d.rawWrote.back().first == 0x021018u && d.rawWrote.back().second == 0x1800u);
    assert(!cutPicture({ 0, 0, 1920, 1080 }, { 0, 0, 3840, 2160 }, 2u, p));     // no scaling
    assert(!cutPicture({ 0, 0, 2, 100 }, { 0, 0, 2, 100 }, 2u, p) && !cutPicture({ 0, 0, 0, 1 }, { 0, 0, 1, 1 }, 1u, p));

    // Who else holds something we need
    assert(!controllerBusy(0u, 2u, 3u, 0x30000u, 0x30000u, 0u, 2u));    // the panel, as read on the tablet
    assert(controllerBusy(0u, 2u, 0x23u, 0u, 0u, 0u, 2u) && !controllerBusy(0u, 2u, 0x23u, 0u, 0u, 0u, 1u));    // mixer 5 taken
    assert(controllerBusy(0u, 2u, 3u, 2u, 0u, 0u, 2u) && controllerBusy(0u, 2u, 3u, 0u, 0u, 4u, 2u));
    assert(controllerBusy(1u, 0u, 1u, 0u, 0u, 0u, 1u) && controllerBusy(2u, ~0u, 0u, 0u, 0u, 0u, 1u));
}

} // namespace

int main() {
    testClocks();
    testOffIsAsBefore();
    testPlans();
    testLinkValues();
    testEdid();
    testOneMixerAsBefore();
    testTwoMixers();
    std::printf("dp_wide_host_test: ALL PASS\n");
    return 0;
}
