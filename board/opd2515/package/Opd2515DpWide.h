// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): wide modes of the USB-C screen, 3840x2160 at 60 Hz and what lies between. Pure logic, no kernel.
//
// One layer mixer carries 2560 pixels per line and one pixel per display clock (337 MHz here). For more the stock driver joins two
// mixers of a pair in front of one interface ("3D merge") and lets each pixel clock carry two pixels ("wide bus"). No compression is
// needed for that. The panel owns mixers 0/1, pipes VIG 0/1, controller 0 and interface 1; everything named here is free.
//
// Everything is behind a setting that is off by default. Off, and for a mode one mixer can carry, the register values are those of before.
#ifndef OPD2515_DP_WIDE_H
#define OPD2515_DP_WIDE_H

#include "Opd2515DpProto.h"

#include <stdint.h>

namespace opd2515_dpwide {

using opd2515_dp::BuiltinTiming;
using opd2515_dp::DpoIntfTiming;
using opd2515_dp::DpTimingMode;
using opd2515_dp::DpTuResult;
using opd2515_dp::DpTuRow;
using opd2515_dp::EdidSummary;

// ---------------------------------------------------------------------------
// 1. The setting
// ---------------------------------------------------------------------------
enum Level : uint32_t {
    kOff        = 0u,   // as before: one mixer, 2560 wide at most
    kAuto       = 1u,   // two mixers and the wide bus, only for a mode one mixer cannot carry
    kTestMixers = 2u,   // tests with an ordinary screen: two mixers for every mode, the old bus
    kTestBus    = 3u,   // the wide bus for every mode, two mixers only where needed
    kTestBoth   = 4u,   // both for every mode
    kLevels     = 5u,
};

// ---------------------------------------------------------------------------
// 2. Limits (device tree and clock table of the stock kernel)
// ---------------------------------------------------------------------------
constexpr uint32_t kMixerWidth    = 2560u;       // qcom,sde-mixer-linewidth
constexpr uint32_t kMaxWidth      = 2u * kMixerWidth;
constexpr uint32_t kPixelClkKhz   = 675000u;     // dptx0_pixel0_clk, qcom,max-pclk-frequency-khz; the wide bus halves it, 4K at 60 Hz takes 297000
constexpr uint32_t kPrefillLines  = 35u;         // lines a pipe loads ahead of a frame
constexpr uint32_t kPipeKBps      = 4500000u;    // qcom,sde-max-per-pipe-bw-kbps
constexpr uint32_t kMinPart       = 4u;          // two pixels each: a narrower picture is not cut

// The display clock from its PLL (L, fraction) and its divider register. 0: not a state this port sets up.
static inline uint32_t mdpClockKhz(uint32_t pllL, uint32_t pllAlpha, uint32_t rcgCfg) {
    const uint32_t l = pllL & 0xffffu, src = (rcgCfg >> 8) & 7u, div = rcgCfg & 0x1fu;
    if (src != 1u || l == 0u || l > 0x100u || (rcgCfg & 0x3000u) != 0u) return 0u;   // source 1 = PLL 0
    const uint64_t pllHz = 19200000ULL * l + ((19200000ULL * (pllAlpha & 0xffffu)) >> 16);
    const uint32_t khz = static_cast<uint32_t>(pllHz * 2ULL / (div ? div + 1u : 2u) / 1000ULL);
    return (khz >= 100000u && khz <= 700000u) ? khz : 0u;
}

static inline uint32_t hTotal(const DpTimingMode &m) { return static_cast<uint32_t>(m.hdisplay) + m.hfp + m.hsync + m.hbp; }
static inline uint32_t vTotal(const DpTimingMode &m) { return static_cast<uint32_t>(m.vdisplay) + m.vfp + m.vsync + m.vbp; }

// Display clock for one mixer that delivers `pixels` of every line, plus the 5 % both drivers add.
static inline uint32_t mixerClockKhz(const DpTimingMode &m, uint32_t pixels) {
    const uint64_t d = static_cast<uint64_t>(hTotal(m)) * 100ULL;
    return d ? static_cast<uint32_t>((static_cast<uint64_t>(m.pclkKhz) * pixels * 105ULL + d - 1ULL) / d) : ~0u;
}

// Memory traffic of one pipe that reads `pixels` of every line at 4 bytes each; loading ahead of a frame can need more than the frame.
static inline uint32_t pipeKBps(const DpTimingMode &m, uint32_t pixels) {
    const uint32_t htot = hTotal(m);
    if (htot == 0u) return ~0u;
    const uint64_t plane = static_cast<uint64_t>(m.pclkKhz) * pixels * 4ULL / htot;
    const uint32_t back = static_cast<uint32_t>(m.vbp) + m.vsync, all = back + m.vfp;
    const uint32_t lines = (back > kPrefillLines) ? back : (all < kPrefillLines) ? (all ? all : 1u) : kPrefillLines;
    const uint64_t ahead = plane * kPrefillLines / lines;
    const uint64_t most = (ahead > plane) ? ahead : plane;
    return (most > 0xffffffffULL) ? ~0u : static_cast<uint32_t>(most);
}

// ---------------------------------------------------------------------------
// 3. What a mode needs, and whether it can be shown
// ---------------------------------------------------------------------------
enum Why : uint8_t {
    kFits = 0u,
    kLink,          // link rate, converter or the 32 MiB window of a picture (the checks of before)
    kWidth,         // wider than two mixers
    kMixerClock,    // the display clock is too low even for two mixers
    kPixelClock,
    kOdd,           // cannot be halved
    kBandwidth,
    kWhyCount,
};

static inline const char *whyName(uint32_t w) {
    static const char *const kNames[kWhyCount] = { "fits", "link-or-size", "width", "mixer-clock", "pixel-clock", "odd", "bandwidth" };
    return w < kWhyCount ? kNames[w] : "?";
}

struct Limits {
    uint32_t level;
    uint32_t mdpKhz;    // display clock now; it belongs to the panel too and is not changed here
};

struct Plan {
    uint8_t  mixers;
    bool     wideBus;
    Why      why;
    uint32_t mixerKhz;  // display clock needed
    uint32_t pixelKhz;  // pixel clock to set
    uint32_t busKBps;   // memory traffic of the external screen, with a fifth on top
};

static inline Plan planMode(const DpTimingMode &m, const Limits &lim) {
    Plan p = { 1u, false, kFits, mixerClockKhz(m, m.hdisplay), m.pclkKhz, 0u };
    const bool narrow = m.hdisplay <= kMixerWidth;
    if (lim.level == kOff || lim.level >= kLevels || lim.mdpKhz == 0u) {
        p.why = narrow ? kFits : kWidth;
        return p;
    }
    const bool one    = narrow && p.mixerKhz <= lim.mdpKhz;
    const bool two    = !one || lim.level == kTestMixers || lim.level == kTestBoth;
    const bool bus    = lim.level >= kTestBus || (lim.level == kAuto && two);
    const bool halves = !(two && (m.hdisplay & 3u) != 0u) &&
                        !(bus && ((m.hdisplay | m.hsync | (static_cast<uint32_t>(m.hfp) + m.hbp)) & 1u) != 0u);
    if (halves) {
        p.mixers  = two ? 2u : 1u;
        p.wideBus = bus;
    } else if (!one) {
        p.why = kOdd;
        return p;
    }
    // Two mixers: the whole line, blanking included, is shared as in the stock driver.
    if (p.mixers == 2u) p.mixerKhz = mixerClockKhz(m, (hTotal(m) + 1u) / 2u);
    if (p.wideBus)      p.pixelKhz = m.pclkKhz / 2u;
    const uint32_t pipe = pipeKBps(m, m.hdisplay / p.mixers);
    const uint64_t bus12 = static_cast<uint64_t>(pipe) * p.mixers * 12ULL / 10ULL;
    p.busKBps = (bus12 > 0xffffffffULL) ? ~0u : static_cast<uint32_t>(bus12);

    if (m.hdisplay > kMixerWidth * p.mixers)                    p.why = kWidth;
    else if (p.mixerKhz > lim.mdpKhz)                           p.why = kMixerClock;
    else if (p.pixelKhz > kPixelClkKhz)                         p.why = kPixelClock;
    else if (pipe > kPipeKBps)                                  p.why = kBandwidth;
    return p;
}

static inline Why checkMode(const DpTimingMode &m, const EdidSummary &edid, uint8_t bwCode, uint8_t lanes, uint32_t tmdsKhz, const Limits &lim) {
    const uint32_t width = (lim.level == kOff) ? kMixerWidth : kMaxWidth;
    if (!opd2515_dp::dpModeFitsAll(m, edid, bwCode, lanes, width, tmdsKhz)) return m.hdisplay > width ? kWidth : kLink;
    return planMode(m, lim).why;
}

static inline int pickBest(const EdidSummary &edid, uint8_t bwCode, uint8_t lanes, uint32_t tmdsKhz, const Limits &lim) {
    if (lim.level == kOff) return opd2515_dp::pickBestDpMode(edid, bwCode, lanes, kMixerWidth, tmdsKhz);
    int best = -1;
    uint64_t bestKey = 0ULL;
    for (uint32_t i = 0u; i < edid.modeCount; ++i) {
        if (checkMode(edid.modes[i], edid, bwCode, lanes, tmdsKhz, lim) != kFits) continue;
        const uint64_t k = opd2515_dp::dpModeScore(edid.modes[i], edid.placeholder);
        if (k > bestKey) { bestKey = k; best = static_cast<int>(i); }
    }
    return best;
}

// ---------------------------------------------------------------------------
// 4. More of the EDID: the modes and limits the first parser leaves out
// ---------------------------------------------------------------------------
struct Extras {
    uint32_t added, swapped, full, badBlocks;
    uint32_t tmdsKhz;       // fastest HDMI signal the screen takes; 0 = says nothing about HDMI
    uint32_t y420Only;      // modes offered as YCbCr 4:2:0 only: never shown, this port sends RGB
    uint32_t y420Too;
};

constexpr BuiltinTiming kMoreVics[] = {
    { 2560, 1080, 3000, 1100,  248, 44, 4,  5, 0, 90, 198000u },
    { 2560, 1080, 2970, 1250,  218, 44, 4,  5, 0, 91, 371250u },
    { 2560, 1080, 3300, 1250,  548, 44, 4,  5, 0, 92, 495000u },
    { 3840, 2160, 5500, 2250, 1276, 88, 8, 10, 0, 93, 297000u },
    { 3840, 2160, 5280, 2250, 1056, 88, 8, 10, 0, 94, 297000u },
    { 3840, 2160, 4400, 2250,  176, 88, 8, 10, 0, 95, 297000u },
    { 3840, 2160, 5280, 2250, 1056, 88, 8, 10, 0, 96, 594000u },
    { 3840, 2160, 4400, 2250,  176, 88, 8, 10, 0, 97, 594000u },
};

// The same size and rate can be listed with a faster and a slower pixel clock. Kept is the first, unless only the later one fits the link.
static inline void addMode(EdidSummary *s, const DpTimingMode &m, uint8_t bwCode, uint8_t lanes, Extras *x) {
    if (m.interlaced || m.hdisplay < 640u || m.vdisplay < 480u) return;
    for (uint32_t i = 0u; i < s->modeCount; ++i) {
        DpTimingMode &e = s->modes[i];
        const uint32_t dr = (e.vrefreshMhz > m.vrefreshMhz) ? e.vrefreshMhz - m.vrefreshMhz : m.vrefreshMhz - e.vrefreshMhz;
        if (e.hdisplay != m.hdisplay || e.vdisplay != m.vdisplay || dr >= 500u) continue;
        const uint8_t pref = (e.preferred || m.preferred) ? 1u : 0u;
        if (!opd2515_dp::dpModeFitsLink(e.pclkKhz, bwCode, lanes, 24u) && opd2515_dp::dpModeFitsLink(m.pclkKhz, bwCode, lanes, 24u)) {
            e = m;
            e.preferred = pref;
            x->swapped++;
        } else {
            e.preferred = pref;
        }
        return;
    }
    if (s->modeCount >= opd2515_dp::kMaxParsedModes) { x->full++; return; }
    s->modes[s->modeCount++] = m;
    x->added++;
}

static inline void addBuiltinMode(EdidSummary *s, const BuiltinTiming &b, uint8_t bwCode, uint8_t lanes, Extras *x) {
    DpTimingMode m = {};
    const uint32_t frame = static_cast<uint32_t>(b.htot) * b.vtot;
    m.pclkKhz     = b.pclkKhz;
    m.vrefreshMhz = static_cast<uint32_t>((static_cast<uint64_t>(b.pclkKhz) * 1000000ULL + frame / 2u) / frame);
    m.hdisplay    = b.w;
    m.hfp         = b.hfp;
    m.hsync       = b.hsw;
    m.hbp         = static_cast<uint16_t>(b.htot - b.w - b.hfp - b.hsw);
    m.vdisplay    = b.h;
    m.vfp         = b.vfp;
    m.vsync       = b.vsw;
    m.vbp         = static_cast<uint16_t>(b.vtot - b.h - b.vfp - b.vsw);
    m.hsyncNeg    = (b.flags & 1u) ? 1u : 0u;
    m.vsyncNeg    = (b.flags & 2u) ? 1u : 0u;
    addMode(s, m, bwCode, lanes, x);
}

static inline void addVic(EdidSummary *s, uint32_t vic, uint8_t bwCode, uint8_t lanes, Extras *x) {
    if (vic == 0u) return;
    if (vic == 3u) vic = 2u;
    else if (vic == 18u) vic = 17u;
    else if (vic >= 103u && vic <= 107u) vic -= 10u; // the same timings for a 64:27 picture
    for (const BuiltinTiming &b : kMoreVics) {
        if (b.vic != vic) continue;
        addBuiltinMode(s, b, bwCode, lanes, x);
        return;
    }
    for (const BuiltinTiming &b : opd2515_dp::kBuiltinTimings) {
        if (b.vic != vic) continue;
        addBuiltinMode(s, b, bwCode, lanes, x);
        return;
    }
}

// One detailed timing of DisplayID: 20 bytes, every field stored less one. Type I counts the clock in 10 kHz, type VII in 1 kHz.
static inline bool parseDisplayIdTiming(const uint8_t *d, bool type7, DpTimingMode *out) {
    const uint32_t clk  = (d[0] | (static_cast<uint32_t>(d[1]) << 8) | (static_cast<uint32_t>(d[2]) << 16)) + 1u;
    const uint32_t ha   = (d[4]  | (static_cast<uint32_t>(d[5])  << 8)) + 1u;
    const uint32_t hbl  = (d[6]  | (static_cast<uint32_t>(d[7])  << 8)) + 1u;
    const uint32_t hfp  = (d[8]  | (static_cast<uint32_t>(d[9] & 0x7fu) << 8)) + 1u;
    const uint32_t hsw  = (d[10] | (static_cast<uint32_t>(d[11]) << 8)) + 1u;
    const uint32_t va   = (d[12] | (static_cast<uint32_t>(d[13]) << 8)) + 1u;
    const uint32_t vbl  = (d[14] | (static_cast<uint32_t>(d[15]) << 8)) + 1u;
    const uint32_t vfp  = (d[16] | (static_cast<uint32_t>(d[17] & 0x7fu) << 8)) + 1u;
    const uint32_t vsw  = (d[18] | (static_cast<uint32_t>(d[19]) << 8)) + 1u;
    if (ha < 320u || ha > 0x3fffu || va < 240u || va > 0x3fffu || hbl > 0x3fffu || vbl > 0x3fffu ||
        hbl <= hfp + hsw || vbl <= vfp + vsw) return false;
    const uint64_t frame = static_cast<uint64_t>(ha + hbl) * (va + vbl);
    *out = {};
    out->pclkKhz     = type7 ? clk : clk * 10u;
    out->vrefreshMhz = static_cast<uint32_t>((static_cast<uint64_t>(out->pclkKhz) * 1000000ULL + frame / 2ULL) / frame);
    out->hdisplay    = static_cast<uint16_t>(ha);
    out->hfp         = static_cast<uint16_t>(hfp);
    out->hsync       = static_cast<uint16_t>(hsw);
    out->hbp         = static_cast<uint16_t>(hbl - hfp - hsw);
    out->vdisplay    = static_cast<uint16_t>(va);
    out->vfp         = static_cast<uint16_t>(vfp);
    out->vsync       = static_cast<uint16_t>(vsw);
    out->vbp         = static_cast<uint16_t>(vbl - vfp - vsw);
    out->hsyncNeg    = (d[9] & 0x80u) ? 0u : 1u;
    out->vsyncNeg    = (d[17] & 0x80u) ? 0u : 1u;
    out->preferred   = (d[3] & 0x80u) ? 1u : 0u;
    out->interlaced  = (d[3] & 0x10u) ? 1u : 0u;
    return true;
}

static inline void addCtaData(const uint8_t *d, uint32_t n, EdidSummary *s, uint8_t bwCode, uint8_t lanes, Extras *x);

static inline void addDisplayId(const uint8_t *blk, EdidSummary *s, uint8_t bwCode, uint8_t lanes, Extras *x) {
    const uint8_t verMajor = blk[1] >> 4;
    const uint32_t dispLen = blk[2];
    if ((verMajor != 1u && verMajor != 2u) || dispLen == 0u || dispLen > 121u) { x->badBlocks++; return; }
    uint8_t csum = 0u;
    for (uint32_t j = 1u; j <= 5u + dispLen; ++j) csum = static_cast<uint8_t>(csum + blk[j]);
    if (csum != 0u) { x->badBlocks++; return; }
    s->extValid = true;
    const uint32_t end = 5u + dispLen;
    for (uint32_t i = 5u; i + 3u <= end; ) {
        const uint32_t tag = blk[i], rev = blk[i + 1u], len = blk[i + 2u], next = i + 3u + len;
        if ((tag == 0u && rev == 0u && len == 0u) || next > end) return;
        if (tag == 0x03u || tag == 0x22u) {
            const uint32_t step = 20u + ((tag == 0x22u && (rev & 7u) >= 2u) ? ((rev >> 4) & 7u) : 0u);
            for (uint32_t k = i + 3u; k + step <= next; k += step) {
                DpTimingMode m = {};
                if (parseDisplayIdTiming(blk + k, tag == 0x22u, &m)) addMode(s, m, bwCode, lanes, x);
            }
        } else if (tag == 0x81u) {
            for (uint32_t k = i + 3u; k < next; ) {
                const uint32_t n = blk[k] & 0x1fu;
                if (k + 1u + n > next) break;
                addCtaData(blk + k, n, s, bwCode, lanes, x);
                k += n + 1u;
            }
        }
        i = next;
    }
}

// `d` points at the block's header byte, `n` is its length without that byte.
static inline void addCtaData(const uint8_t *d, uint32_t n, EdidSummary *s, uint8_t bwCode, uint8_t lanes, Extras *x) {
    const uint32_t tag = d[0] >> 5;
    if (tag == 1u && n >= 3u) {
        s->basicAudio = true;
    } else if (tag == 2u) {
        for (uint32_t k = 1u; k <= n; ++k) addVic(s, (d[k] >= 129u && d[k] <= 192u) ? (d[k] & 0x7fu) : d[k], bwCode, lanes, x);
    } else if (tag == 3u && n >= 5u && d[1] == 0x03u && d[2] == 0x0cu && d[3] == 0x00u) {      // HDMI
        const uint32_t khz = (n >= 7u && d[7] != 0u) ? d[7] * 5000u : 165000u;
        if (khz > x->tmdsKhz) x->tmdsKhz = khz;
        if (n < 8u || (d[8] & 0x20u) == 0u) return;
        const uint32_t at = 10u + ((d[8] & 0x80u) ? 2u : 0u) + ((d[8] & 0x40u) ? 2u : 0u);
        if (n < at) return;
        for (uint32_t k = 1u; k <= static_cast<uint32_t>(d[at] >> 5) && at + k <= n; ++k) {
            const uint32_t v = d[at + k];
            if (v >= 1u && v <= 3u) addVic(s, 96u - v, bwCode, lanes, x);                      // 1, 2, 3 = 30, 25, 24 Hz
        }
    } else if ((tag == 3u && n >= 5u && d[1] == 0xd8u && d[2] == 0x5du && d[3] == 0xc4u) || (tag == 7u && n >= 5u && d[1] == 0x79u)) {
        if (d[5] * 5000u > x->tmdsKhz) x->tmdsKhz = d[5] * 5000u;                              // HDMI 2.0 and later
    } else if (tag == 7u && n >= 2u && d[1] == 0x0eu) {
        x->y420Only += n - 1u;
    } else if (tag == 7u && n >= 1u && d[1] == 0x0fu) {
        for (uint32_t k = 2u; k <= n; ++k) for (uint32_t b = d[k]; b; b &= b - 1u) x->y420Too++;
    }
}

static inline void addDtds(const uint8_t *from, const uint8_t *end, EdidSummary *s, uint8_t bwCode, uint8_t lanes, Extras *x) {
    for (const uint8_t *d = from; d + 18 <= end; d += 18) {
        DpTimingMode m = {};
        if (opd2515_dp::parseEdidDtd(d, false, &m)) addMode(s, m, bwCode, lanes, x);
    }
}

// One extension block: CTA-861 or DisplayID. bwCode and lanes: the most the link can do.
static inline void completeBlock(const uint8_t *b, uint8_t bwCode, uint8_t lanes, EdidSummary *s, Extras *x) {
    if (!opd2515_dp::edidBlockContentOk(b, false)) { x->badBlocks++; return; }
    if (b[0] == 0x70u) {
        addDisplayId(b, s, bwCode, lanes, x);
    } else if (b[0] == 0x02u) {
        s->extValid = true;
        if ((b[3] & 0x40u) != 0u) s->basicAudio = true;
        if (b[2] >= 4u && b[2] <= 127u) {
            for (uint32_t i = 4u; i < b[2]; ) {
                const uint32_t n = b[i] & 0x1fu;
                if (i + n >= b[2]) break;
                addCtaData(b + i, n, s, bwCode, lanes, x);
                i += n + 1u;
            }
            addDtds(b + b[2], b + 127, s, bwCode, lanes, x);
        }
    }
}

// Goes through the blocks again and completes `s`, which the first parser filled.
static inline void completeModes(const uint8_t *edid, uint32_t len, uint8_t bwCode, uint8_t lanes, EdidSummary *s, Extras *x) {
    if (!edid || !s || !x || !s->valid || len < 128u) return;
    addDtds(edid + 54, edid + 126, s, bwCode, lanes, x);
    const uint32_t availBlocks = len / 128u;
    const uint32_t declBlocks  = 1u + static_cast<uint32_t>(s->extCount);
    uint32_t maxBlocks = (declBlocks < availBlocks) ? declBlocks : availBlocks;
    if (maxBlocks > opd2515_dp::kMaxEdidBlocks) maxBlocks = opd2515_dp::kMaxEdidBlocks;
    for (uint32_t blk = 1u; blk < maxBlocks; ++blk) completeBlock(edid + blk * 128u, bwCode, lanes, s, x);
}

// ---------------------------------------------------------------------------
// 5. Link: transfer units and the test picture of the DP block
// ---------------------------------------------------------------------------
// What the stock driver's calculation gives for the usual wide timings. { clock, width, total, delay, rate, lanes, tu, valid, lower, up, down }
constexpr DpTuRow kWideTuRows[] = {
    { 533250u, 3840u, 4000u, 18u, opd2515_dp::kRateHbr2, 4u, 35u, 27u, 26u,  2u,  1u },
    { 533250u, 3840u, 4000u, 10u, opd2515_dp::kRateHbr3, 2u, 31u, 32u, 31u,  3u,  2u },
    { 533250u, 3840u, 4000u, 31u, opd2515_dp::kRateHbr3, 4u, 35u, 18u, 17u,  7u,  2u },
    { 297000u, 3840u, 4400u, 31u, opd2515_dp::kRateHbr2, 4u, 31u, 14u, 13u,  1u,  4u },
    { 395000u, 3840u, 4000u, 30u, opd2515_dp::kRateHbr2, 4u, 40u, 23u, 22u,  1u,  1u },
    { 395000u, 3840u, 4000u, 25u, opd2515_dp::kRateHbr3, 2u, 47u, 36u, 35u,  1u,  8u },
    { 319750u, 3440u, 3600u, 17u, opd2515_dp::kRateHbr2, 2u, 32u, 30u, 29u,  5u, 11u },
    { 319750u, 3440u, 3600u, 34u, opd2515_dp::kRateHbr2, 4u, 31u, 15u, 14u,  3u, 11u },
    { 319750u, 3440u, 3600u, 38u, opd2515_dp::kRateHbr3, 2u, 32u, 20u, 19u, 13u, 11u },
    { 543500u, 3440u, 3600u, 15u, opd2515_dp::kRateHbr2, 4u, 33u, 26u, 25u,  2u,  1u },
    { 543500u, 3440u, 3600u, 32u, opd2515_dp::kRateHbr3, 4u, 41u, 22u, 21u,  1u,  6u },
    { 497750u, 2560u, 2720u, 25u, opd2515_dp::kRateHbr2, 4u, 36u, 26u, 25u, 11u,  8u },
    { 497750u, 2560u, 2720u, 12u, opd2515_dp::kRateHbr3, 2u, 31u, 30u, 29u,  1u,  1u },
};

// Only for a mode on the wide path; the others keep calcDpTu() alone.
static inline DpTuResult wideTu(const DpTimingMode &m, uint8_t bwCode, uint8_t lanes) {
    const uint32_t htot = hTotal(m);
    for (const DpTuRow &r : kWideTuRows) {
        if (r.pclkKhz != m.pclkKhz || r.w != m.hdisplay || r.htot != htot || r.bwCode != bwCode || r.lanes != lanes) continue;
        DpTuResult t = {};
        t.tuReg          = r.tu;
        t.validBoundary  = r.vb | (static_cast<uint32_t>(r.delay) << 16);
        t.validBoundary2 = 1u | (static_cast<uint32_t>(r.lo) << 1) | (static_cast<uint32_t>(r.up) << 16) | (static_cast<uint32_t>(r.dn) << 20);
        t.fromTable      = true;
        return t;
    }
    return opd2515_dp::calcDpTu(m, bwCode, lanes);
}

struct TpgTiming { uint32_t hsyncCtl, vperiod, vpulse, hctl, vstart, vend; };

static inline TpgTiming tpgTiming(const DpTimingMode &m, bool wideBus) {
    uint32_t w = m.hdisplay, fp = m.hfp, sw = m.hsync, bp = m.hbp;
    if (wideBus) { w >>= 1; bp = (bp + fp) >> 1; fp = 0u; sw >>= 1; }
    const uint32_t ht = w + fp + sw + bp, vt = vTotal(m), hs = sw + bp;
    TpgTiming t = {};
    t.hsyncCtl = (ht << 16) | sw;
    t.vperiod  = vt * ht;
    t.vpulse   = static_cast<uint32_t>(m.vsync) * ht;
    t.hctl     = ((ht - fp - 1u) << 16) | hs;
    t.vstart   = (static_cast<uint32_t>(m.vsync) + m.vbp) * ht + hs;
    t.vend     = (vt - m.vfp) * ht - 1u - fp;
    return t;
}

// The screen's own error counters (DPCD 0x210): two bytes a lane, valid with bit 15, and cleared by the read. Returns the lanes that counted.
static inline uint32_t addSymbolErrors(const uint8_t raw[8], uint8_t lanes, uint32_t sum[4]) {
    uint32_t valid = 0u;
    for (uint32_t i = 0u; i < lanes && i < 4u; ++i) {
        const uint32_t v = raw[2u * i] | (static_cast<uint32_t>(raw[2u * i + 1u]) << 8);
        if ((v & 0x8000u) == 0u) continue;
        sum[i] += v & 0x7fffu;
        ++valid;
    }
    return valid;
}

// ---------------------------------------------------------------------------
// 6. The display block: one picture through one or two pipes
// ---------------------------------------------------------------------------
constexpr uint32_t kPipeOff[2]  = { 0x098000u, 0x0a1000u };    // DMA 0, DMA 1; their first rectangle at +0x1000
constexpr uint32_t kMixerOff[2] = { 0x124000u, 0x12c000u };    // mixers 4 and 5, a pair; they feed ping-pong 4 and 5
constexpr uint32_t kMergeOff    = 0x166000u;                   // the merge block of ping-pong 4 and 5
constexpr uint32_t kIntfOff     = 0x18e000u;
constexpr uint32_t kCtlOff      = 0x021000u;
constexpr uint32_t kVigOff      = 0x02c000u;                   // the panel's first pipe, read only: priorities are copied from it
constexpr uint32_t kVigRecOff   = 0x02d000u;
constexpr uint32_t kFlushPipe[3]  = { 0u, 1u << 11, (1u << 11) | (1u << 12) };
constexpr uint32_t kFlushAll[3]   = { 0u, (1u << 11) | (1u << 10) | (1u << 17) | (1u << 31),
                                      (1u << 11) | (1u << 10) | (1u << 17) | (1u << 31) | (1u << 12) | (1u << 20) | (1u << 23) };
constexpr uint32_t kMergeBit    = 1u << 2;                     // merge block 2 in the controller's registers
constexpr uint32_t kMergeSideBySide = 3u;                      // on, "row interleave": left and right half of a line
constexpr uint32_t kJournalCap  = 160u;

struct Rect { uint32_t x, y, w, h; };
struct Part { Rect src, dst; };

// Cuts one picture for `mixers` pipes. No scaling. The cut lies in the middle of the picture, on an even pixel.
static inline bool cutPicture(const Rect &src, const Rect &dst, uint32_t mixers, Part out[2]) {
    if (src.w == 0u || src.h == 0u || dst.w == 0u || dst.h == 0u) return false;
    out[0] = { src, dst };
    if (mixers < 2u) return true;
    if (src.w != dst.w || src.h != dst.h || dst.w < kMinPart) return false;
    const uint32_t left = (dst.w / 2u) & ~1u;
    out[1] = out[0];
    out[0].src.w = out[0].dst.w = left;
    out[1].src.x += left;
    out[1].dst.x += left;
    out[1].src.w = out[1].dst.w = dst.w - left;
    return true;
}

static inline uint32_t pack(uint32_t high, uint32_t low) { return (high << 16) | (low & 0xffffu); }

// `Io` has rd(offset), wr(offset, value) which remembers the old value, and raw(offset, value) which does not.
template <class Io>
static inline void setPipe(Io &io, uint32_t i, const Part &p, uint32_t iova, uint32_t stride) {
    const uint32_t sb = kPipeOff[i], r = sb + 0x1000u;
    io.wr(sb + 0x10u, 0u);
    for (uint32_t q = 0x28u; q <= 0x38u; q += 4u) io.wr(sb + q, io.rd(kVigOff + q));
    io.wr(r + 0x00u, 0x000236ffu);                              // XRGB8888
    io.wr(r + 0x04u, 0x03020001u);                              // BGRA unpack
    io.wr(r + 0x08u, 0x80000000u | (i ? 1u << 4 : 0u));         // PE_OVERRIDE; bit 4: the right one of two pipes in a layer
    io.wr(r + 0x14u, pack(p.src.h, p.src.w));
    io.wr(r + 0x18u, pack(p.src.y, p.src.x));
    io.wr(r + 0x1cu, pack(p.dst.h, p.dst.w));
    io.wr(r + 0x20u, pack(p.dst.y, p.dst.x));
    io.wr(r + 0x24u, 0u);
    io.wr(r + 0x28u, 0u);
    io.wr(r + 0x40u, 0u);
    io.wr(r + 0x44u, 0u);
    io.wr(r + 0x4cu, iova);
    io.wr(r + 0x50u, 0u);
    io.wr(r + 0x54u, 0u);
    io.wr(r + 0x58u, 0u);
    io.wr(r + 0x5cu, stride);
    io.wr(r + 0x60u, 0u);
    io.wr(r + 0x78u, io.rd(kVigRecOff + 0x78u));                // CDP
}

// Both mixers of a pair get the same layer list and see the whole line; the second one shows its right half.
template <class Io>
static inline void setMixer(Io &io, uint32_t i, uint32_t w, uint32_t h, uint32_t layer) {
    const uint32_t lm = kMixerOff[i];
    io.wr(lm + 0x00u, (io.rd(lm) & ~(1u << 31)) | (i << 31));
    io.wr(lm + 0x04u, pack(h, w));
    io.wr(lm + 0x14u, 0xc0c0u);
    io.wr(lm + 0x1cu, 0u);
    io.wr(lm + 0x20u, 0u);
    io.wr(lm + 0x40u, 0x100u);
    io.wr(lm + 0x44u, layer);
    io.wr(lm + 0x48u, 0x03ff0000u);
    for (uint32_t s = 1u; s <= 10u; ++s) {
        if (io.rd(lm + 0x44u + s * 0x30u) != 0xc0c0u) io.wr(lm + 0x44u + s * 0x30u, 0xc0c0u);
    }
}

template <class Io>
static inline void setInterface(Io &io, const DpoIntfTiming &t) {
    const uint32_t in = kIntfOff;
    io.wr(in + 0x08u, t.hsync);
    io.wr(in + 0x0cu, t.vper);
    io.wr(in + 0x14u, t.vpw);
    io.wr(in + 0x3cu, t.dhctl);
    io.wr(in + 0x1cu, t.dvs);
    io.wr(in + 0x24u, t.dve);
    io.wr(in + 0x40u, t.dhctl);
    io.wr(in + 0x2cu, t.avs);
    io.wr(in + 0x34u, t.ave);
    io.wr(in + 0x44u, 0u);
    io.wr(in + 0x48u, 0xffu);
    io.wr(in + 0x4cu, 0u);
    io.wr(in + 0x50u, t.pol);
    io.wr(in + 0xa8u, 3u);
    if (t.fetch) io.wr(in + 0x170u, t.fetch);
    io.wr(in + 0x04u, (io.rd(in + 0x04u) & ~(1u << 31)) | (1u << 29) | (1u << 30) | (t.fetch ? (1u << 31) : 0u));
    io.wr(in + 0x90u, 0x213fu);
    io.wr(in + 0x60u, t.cfg2);
    io.wr(in + 0x64u, t.ddhctl);
    io.wr(in + 0x68u, 0u);
    io.wr(in + 0x25cu, (io.rd(in + 0x25cu) & ~0xfu) | 4u);      // from ping-pong 4, also when two are merged
}

template <class Io>
static inline void setController(Io &io, uint32_t mixers) {
    const uint32_t c = kCtlOff, pipes = (mixers == 2u) ? 3u : 1u;
    io.wr(c + 0x14u, 0xfu << 28);                               // video mode; no start bit on DPU 13
    io.wr(c + 0xf4u, 1u);
    io.wr(c + 0xfcu, pipes);
    io.wr(c + 0x12cu, pipes);
    io.wr(c + 0x130u, pipes << 4);
    if (mixers == 2u) io.wr(c + 0xe4u, kMergeBit);
}

// Makes the hardware take over what was written, also after everything was put back.
template <class Io>
static inline void commit(Io &io, uint32_t mixers) {
    if (mixers == 2u) io.raw(kCtlOff + 0x100u, kMergeBit);
    io.raw(kCtlOff + 0x110u, 1u);
    io.raw(kCtlOff + 0x018u, kFlushAll[mixers]);
}

template <class Io>
static inline bool setScreen(Io &io, uint32_t mixers, uint32_t w, uint32_t h, uint32_t iova, const DpoIntfTiming &t) {
    Part p[2] = {};
    const Rect all = { 0u, 0u, w, h };
    if (mixers < 1u || mixers > 2u || !cutPicture(all, all, mixers, p)) return false;
    for (uint32_t i = 0u; i < mixers; ++i) setPipe(io, i, p[i], iova, w * 4u);
    for (uint32_t i = 0u; i < mixers; ++i) setMixer(io, i, w / mixers, h, (mixers == 2u) ? 0x0100u : 0xc000u);   // layer: right pipe, left pipe
    if (mixers == 2u) io.wr(kMergeOff + 0x04u, kMergeSideBySide);
    setInterface(io, t);
    setController(io, mixers);
    return true;
}

// The next picture. One write to the flush register, so both halves change in the same frame.
template <class Io>
static inline void showPicture(Io &io, uint32_t mixers, const Part p[2], uint32_t iova, uint32_t stride) {
    for (uint32_t i = 0u; i < mixers; ++i) {
        const uint32_t r = kPipeOff[i] + 0x1000u;
        io.raw(r + 0x14u, pack(p[i].src.h, p[i].src.w));
        io.raw(r + 0x18u, pack(p[i].src.y, p[i].src.x));
        io.raw(r + 0x1cu, pack(p[i].dst.h, p[i].dst.w));
        io.raw(r + 0x20u, pack(p[i].dst.y, p[i].dst.x));
        io.raw(r + 0x4cu, iova);
        io.raw(r + 0x5cu, stride & 0xffffu);
    }
    io.raw(kCtlOff + 0x018u, kFlushPipe[mixers]);
}

// Whether controller `ctl` holds anything the external screen would take. `merge` counts only for two mixers.
static inline bool controllerBusy(uint32_t ctl, uint32_t intf, uint32_t layer, uint32_t pipe, uint32_t fetch, uint32_t merge, uint32_t mixers) {
    const uint32_t pipes = (mixers == 2u) ? 3u : 1u;
    return intf == ~0u || (intf & 1u) != 0u || (layer & (pipes << 4)) != 0u || ((pipe | fetch) & pipes) != 0u ||
           (mixers == 2u && (merge & kMergeBit) != 0u) || (ctl == 1u && (intf | layer | pipe | fetch) != 0u);
}

} // namespace opd2515_dpwide

#endif // OPD2515_DP_WIDE_H
