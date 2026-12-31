// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): RAW10 BGGR -> NV12 ('420v', BT.709) for 1920x1080 and 1280x720.
// No kernel, Apple or other dependency: the camera extension and tests/camera_hd_host_test.cpp build this same file.
//
// The look is that of opd2515_isp::hd in OPDRaw10Isp.h: the same white balance, colour matrix and curve, and its sharpening
// follows. That one works out the whole frame in several passes, and 1920x1080 from the 2104 columns of the rear camera is a
// slightly reduced copy. This one works out only what is shown, row by row and in vectors, and 1920x1080 is a 1:1 cut-out:
//
//   RAW10 row -> black level and white balance (14 bit linear)
//             -> green at the red and blue sites, along the direction with the smaller gradient
//             -> red and blue from the smooth differences R-G and B-G
//             -> 4-tap resampling, except for the 1:1 cut-out that makes 1920x1080
//             -> colour matrix, curve, BT.709 video range, 2x2 chroma average
//
// 1280x720 upright between black bars is so small that 4 taps would not do: there the 2x2 quads are resampled.
//
// All stages work on a few rows in a scratch block (135 KiB per slice), so nothing large is touched except the RAW frame
// and the output. The inner loops use the vector extension of clang and gcc: one source for NEON on the tablet and SSE on
// the test machine.
#ifndef OPD2515_RAW_HD_ISP_H
#define OPD2515_RAW_HD_ISP_H

#include "OPDRaw10Isp.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace opd2515_hd {

using opd2515_isp::AwbAccum;
using opd2515_isp::IspState;
using opd2515_isp::kBt709;

constexpr int32_t  kWhite        = 16383; // linear white, 14 bit
// Noise goes below black, and it stays there until the output curve: cut off here, only its upper half would go into the
// means that follow, and black would turn grey. Black level 65 times the largest gain of updateIspAwb() is -2641. All
// sums in int16 fit down to -5461.
constexpr int32_t  kFloor        = -4096;
constexpr uint32_t kMaxRawW      = 2112u;
constexpr uint32_t kMaxLine      = 1920u; // longest output line
constexpr uint32_t kHalfLine     = kMaxLine / 2u;
constexpr uint32_t kMaxLines     = 1080u; // most output lines
constexpr uint32_t kPad          = 16u;   // columns around a row, for mirrored edges and whole-vector loops
constexpr uint32_t kHalfRow      = kMaxRawW / 2u + 2u * kPad;
constexpr uint32_t kGreenGainQ10 = 1094u; // same fixed green gain as OPDRaw10Isp.h: (1023 - 64) becomes white

// ---------------------------------------------------------------------------------------------------------------------
// Formats

// These sizes go through this file, the others through opd2515_isp::hd.
static inline bool isHdFormat(uint32_t dstW, uint32_t dstH) {
    return (dstW == 1920u && dstH == 1080u) || (dstW == 1280u && dstH == 720u);
}

// ---------------------------------------------------------------------------------------------------------------------
// Plan: geometry and filter tables. It changes only with the format, the camera or the rotation of the tablet.

struct HdPlan {
    uint32_t rawW, rawH, rawStride, blackLevel;
    uint32_t dstW, dstH;
    uint32_t offX, fitW;                 // columns of the output with the picture; the rest is black
    uint32_t cropX, cropY, cropW, cropH; // part of the RAW frame that is shown
    uint32_t lineLen, lineCount;         // a line runs along a RAW row: an output row, or an output column if upright
    bool     upright;                    // 90 or 270 degrees
    bool     quads;                      // lines come from 2x2 quads
    bool     oneToOne;                   // no resampling
    bool     flipLine, flipOrder;        // samples / lines run against the RAW order
    uint16_t linePos[kMaxLines];         // first of 4 source rows
    int16_t  lineTap[kMaxLines][4];      // Q14
    uint16_t smpPos[kMaxLine];           // first of 4 source columns, already in output order
    int16_t  smpTap[kMaxLine][4];        // Q14
};

// Lanczos filter over 4 source pixels. When the picture gets smaller the sinc is widened by the scale, which weakens
// patterns finer than the output. 4 pixels cannot remove them: of 0.58 periods per output pixel 40 % of the contrast is
// left as a wrong pattern, of 0.74 periods 20 %. Beyond a scale of 2 it gets worse.
static_assert(kMaxRawW <= 2u * 1080u, "4 taps would alias");

static inline double sinc(double x) {
    const double a = 3.14159265358979323846 * x;
    return (a < 1e-6 && a > -1e-6) ? 1.0 : std::sin(a) / a;
}

static inline void buildTaps(uint32_t n, uint32_t srcN, double first, double scale, bool flip,
                             uint16_t *pos, int16_t (*tap)[4]) {
    const double wide = (scale > 1.0) ? scale : 1.0;
    for (uint32_t i = 0u; i < n; ++i) {
        const double c = first + (static_cast<double>(i) + 0.5) * scale - 0.5;
        const int32_t s0 = static_cast<int32_t>(std::floor(c)) - 1;
        int32_t base = s0;
        if (base < 0) base = 0;
        if (base > static_cast<int32_t>(srcN) - 4) base = static_cast<int32_t>(srcN) - 4;
        double w[4] = { 0.0, 0.0, 0.0, 0.0 }, sum = 0.0;
        for (int32_t k = 0; k < 4; ++k) {
            const double x = static_cast<double>(s0 + k) - c; // -2..2
            const double d = sinc(x / wide) * sinc(x * 0.5);
            int32_t at = s0 + k - base; // samples past the edge count for the edge sample
            if (at < 0) at = 0;
            if (at > 3) at = 3;
            w[at] += d;
            sum += d;
        }
        const uint32_t o = flip ? (n - 1u - i) : i;
        for (uint32_t k = 0u; k < 4u; ++k) tap[o][k] = static_cast<int16_t>(std::lround(w[k] * 16384.0 / sum));
        pos[o] = static_cast<uint16_t>(base);
    }
}

// Same framing and the same meaning of `rotCwDeg` and `mirrorX` as opd2515_isp::hd::scaleRotateRgb888ToNv12Slice(): landscape fills the
// output and cuts the longer side, portrait shows the whole picture between two black bars.
// One difference: when a 1:1 cut-out loses less than a tenth of the width, it is used instead of resampling
// (1920 of the 2104 rear columns). It is sharper and cheaper.
static inline bool makeHdPlan(uint32_t rawW, uint32_t rawH, uint32_t rawStride, uint32_t blackLevel,
                              uint32_t rotCwDeg, bool mirrorX, uint32_t dstW, uint32_t dstH, HdPlan *p) {
    if (!p || !isHdFormat(dstW, dstH)) return false;
    if (rawW < 64u || rawW > kMaxRawW || (rawW & 3u) != 0u || rawH < 32u || rawH > rawW || (rawH & 1u) != 0u) return false;
    if (rawStride < rawW / 4u * 5u || blackLevel >= 1023u) return false;

    std::memset(p, 0, sizeof(*p));
    const uint32_t rot = (rotCwDeg / 90u) * 90u % 360u;
    p->rawW = rawW; p->rawH = rawH; p->rawStride = rawStride; p->blackLevel = blackLevel;
    p->dstW = dstW; p->dstH = dstH;
    p->upright   = (rot == 90u || rot == 270u);
    p->flipLine  = (rot == 0u) ? mirrorX : ((rot == 180u) ? !mirrorX : (rot == 270u));
    p->flipOrder = (rot == 0u) ? false : ((rot == 180u) ? true : ((rot == 90u) ? !mirrorX : mirrorX));

    double cropW = rawW, cropH = rawH;
    p->fitW = dstW;
    if (p->upright) {
        p->fitW = (dstH * rawH / rawW) & ~1u;
        p->offX = ((dstW - p->fitW) >> 1) & ~1u;
    } else {
        if (rawW * dstH > rawH * dstW) cropW = static_cast<double>(rawH * dstW) / dstH;
        else                           cropH = static_cast<double>(rawW * dstH) / dstW;
        p->oneToOne = dstW <= rawW && dstH <= rawH && cropW < dstW * 1.1;
        if (p->oneToOne) { cropW = dstW; cropH = dstH; }
    }
    p->cropX = static_cast<uint32_t>((rawW - cropW) * 0.5) & ~1u;
    p->cropY = static_cast<uint32_t>((rawH - cropH) * 0.5) & ~1u;
    p->cropW = static_cast<uint32_t>(cropW);
    p->cropH = static_cast<uint32_t>(cropH);
    p->lineLen   = p->upright ? dstH : dstW; // always a multiple of 8, as the loops over a line need it
    p->lineCount = p->upright ? p->fitW : dstH;
    if (p->oneToOne) return true;

    p->quads = rawW > 2u * p->lineLen; // only 1280x720, upright
    const double unit = p->quads ? 0.5 : 1.0;
    const uint32_t srcW = p->quads ? rawW / 2u : rawW;
    const uint32_t srcH = p->quads ? rawH / 2u : rawH;
    buildTaps(p->lineLen, srcW, (rawW - cropW) * 0.5 * unit, cropW * unit / p->lineLen, p->flipLine, p->smpPos, p->smpTap);
    buildTaps(p->lineCount, srcH, (rawH - cropH) * 0.5 * unit, cropH * unit / p->lineCount, false, p->linePos, p->lineTap);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// Row kernels. They work on whole vectors and may write up to 8 values past the end of a row, which kPad has room for.

typedef uint8_t  U8x16 __attribute__((vector_size(16)));
typedef uint8_t  U8x8  __attribute__((vector_size(8)));
typedef uint16_t U16x8 __attribute__((vector_size(16)));
typedef int16_t  S16x8 __attribute__((vector_size(16)));
typedef int16_t  S16x4 __attribute__((vector_size(8)));
typedef int32_t  S32x4 __attribute__((vector_size(16)));

template <class V> static inline V loadV(const void *p) {
    V v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
template <class V> static inline void storeV(void *p, V v) { std::memcpy(p, &v, sizeof(v)); }

static inline S16x8 clampTo(S16x8 v, int32_t low, int32_t high) {
    const S16x8 l = S16x8{} + static_cast<int16_t>(low), h = S16x8{} + static_cast<int16_t>(high);
    v = (v < l) ? l : v;
    return (v > h) ? h : v;
}
static inline U16x8 absDiff(S16x8 a, S16x8 b) {
    return reinterpret_cast<U16x8>(((a > b) ? a : b) - ((a > b) ? b : a));
}

// (value - black) * gain, 10-bit input, 14-bit output, kFloor..kWhite.
static inline S16x8 gainVector(U16x8 v, U16x8 black, uint32_t gainQ10) {
    const S16x8 a = reinterpret_cast<S16x8>(v) - reinterpret_cast<S16x8>(black);
    const S32x4 gain = S32x4{} + static_cast<int32_t>(gainQ10), low = S32x4{} + kFloor, top = S32x4{} + kWhite;
    S32x4 lo = (__builtin_convertvector(__builtin_shufflevector(a, a, 0, 1, 2, 3), S32x4) * gain) >> 6;
    S32x4 hi = (__builtin_convertvector(__builtin_shufflevector(a, a, 4, 5, 6, 7), S32x4) * gain) >> 6;
    lo = (lo < low) ? low : lo;
    hi = (hi < low) ? low : hi;
    lo = (lo > top) ? top : lo;
    hi = (hi > top) ? top : hi;
    const S16x4 l = __builtin_convertvector(lo, S16x4), h = __builtin_convertvector(hi, S16x4);
    return __builtin_shufflevector(l, h, 0, 1, 2, 3, 4, 5, 6, 7);
}

// Unpack a RAW10 row of `n` pixels (a multiple of 4, at least 16) into even and odd columns and apply the gains.
// Not one byte after the last 5-byte group is read.
static inline void unpackRow(const uint8_t *src, uint32_t n, uint32_t black, uint32_t gainE, uint32_t gainO,
                             int16_t *outE, int16_t *outO) {
    const uint32_t half = n >> 1;
    const U16x8 zero = {}, vBlack = zero + static_cast<uint16_t>(black), three = zero + static_cast<uint16_t>(3);
    const U16x8 shE = { 0, 4, 0, 4, 0, 4, 0, 4 }, shO = { 2, 6, 2, 6, 2, 6, 2, 6 };
    for (uint32_t i = 0u; i < half; i += 8u) {
        if (i + 8u > half) i = half - 8u; // the last block overlaps the one before
        // 16 pixels = 20 bytes: two 16-byte loads at 0 and 4.
        const uint8_t *s = src + i / 2u * 5u;
        const U8x16 a = loadV<U8x16>(s), b = loadV<U8x16>(s + 4);
        const U8x8 e8 = __builtin_shufflevector(a, b, 0, 2, 5, 7, 10, 12, 27, 29);
        const U8x8 o8 = __builtin_shufflevector(a, b, 1, 3, 6, 8, 11, 13, 28, 30);
        const U8x8 l8 = __builtin_shufflevector(a, b, 4, 4, 9, 9, 14, 14, 31, 31);
        const U16x8 low = __builtin_convertvector(l8, U16x8);
        const U16x8 e = (__builtin_convertvector(e8, U16x8) << 2) | ((low >> shE) & three);
        const U16x8 o = (__builtin_convertvector(o8, U16x8) << 2) | ((low >> shO) & three);
        storeV(outE + i, gainVector(e, vBlack, gainE));
        storeV(outO + i, gainVector(o, vBlack, gainO));
    }
}

// Green at a red or blue site, for `n` sites from index 0.
//   gl/gr, gu/gd: the four green neighbours; c, cu/cd: this colour here, two rows above and two rows below.
// Each direction gives the mean of its two greens plus a quarter of the second derivative of the site's own colour (`lap` is half of it). The
// direction with the clearly smaller gradient wins. When they are close (within a quarter, or within 4 codes of the
// 10-bit sensor value, which is noise) the mean of both is taken: choosing would draw a maze into flat areas.
static inline void greenRow(const int16_t *c, const int16_t *gl, const int16_t *gr,
                            const int16_t *cu, const int16_t *cd, const int16_t *gu, const int16_t *gd,
                            uint32_t n, int16_t *outG, int16_t *outK) {
    const S16x8 none = {};
    const U16x8 zero = {}, noise = zero + static_cast<uint16_t>(64);
    for (uint32_t i = 0u; i < n; i += 8u) {
        const S16x8 vc = loadV<S16x8>(c + i);
        const S16x8 l = loadV<S16x8>(gl + i), r = loadV<S16x8>(gr + i);
        const S16x8 u = loadV<S16x8>(gu + i), d = loadV<S16x8>(gd + i);
        const S16x8 lapH = vc - ((loadV<S16x8>(c + i - 1) + loadV<S16x8>(c + i + 1)) >> 1);
        const S16x8 lapV = vc - ((loadV<S16x8>(cu + i) + loadV<S16x8>(cd + i)) >> 1);
        const U16x8 aH = absDiff(lapH, none), aV = absDiff(lapV, none);
        const U16x8 dH = absDiff(l, r) + aH + aH;
        const U16x8 dV = absDiff(u, d) + aV + aV;
        const S16x8 gH = ((l + r) >> 1) + (lapH >> 1);
        const S16x8 gV = ((u + d) >> 1) + (lapV >> 1);
        S16x8 g = gH + ((gV - gH) >> 1);
        g = (dH + noise < dV - (dV >> 2)) ? gH : g;
        g = (dV + noise < dH - (dH >> 2)) ? gV : g;
        g = clampTo(g, kFloor, kWhite);
        storeV(outG + i, g);
        storeV(outK + i, clampTo(vc - g, -kWhite, kWhite)); // two of them are added
    }
}

// All three colours of one RAW row.
//   own:  the site colour (blue on even rows, red on odd rows), gSite: green made there, gKnown: the measured green
//   k:    own colour - green on this row; ku/kd: the other colour - green on the rows above and below
//   side: +1 when the measured green lies right of the site (even rows), -1 when it lies left of it (odd rows)
// site* and green* receive the colours at the two kinds of column.
static inline void colourRow(const int16_t *own, const int16_t *gSite, const int16_t *gKnown,
                             const int16_t *k, const int16_t *ku, const int16_t *kd, int32_t side, uint32_t n,
                             int16_t *siteOwn, int16_t *siteG, int16_t *siteOther,
                             int16_t *greenOwn, int16_t *greenG, int16_t *greenOther) {
    for (uint32_t i = 0u; i < n; i += 8u) {
        const S16x8 g = loadV<S16x8>(gSite + i), gk = loadV<S16x8>(gKnown + i);
        const S16x8 v  = (loadV<S16x8>(ku + i) + loadV<S16x8>(kd + i)) >> 1;
        const S16x8 v2 = (loadV<S16x8>(ku + i - side) + loadV<S16x8>(kd + i - side)) >> 1;
        storeV(siteOwn + i, loadV<S16x8>(own + i));
        storeV(siteG + i, g);
        storeV(siteOther + i, clampTo(g + ((v + v2) >> 1), kFloor, kWhite));
        storeV(greenOwn + i, clampTo(gk + ((loadV<S16x8>(k + i) + loadV<S16x8>(k + i + side)) >> 1), kFloor, kWhite));
        storeV(greenG + i, gk);
        storeV(greenOther + i, clampTo(gk + v, kFloor, kWhite));
    }
}

// Four rows -> one. Not clamped, and neither is the next step: the positive taps add up to less than 1.2, so after both filters
// everything lies within -14000..26300.
static inline S16x8 blendVector(const int16_t *const s[4], const S32x4 w[4], uint32_t i) {
    S32x4 lo = S32x4{} + 8192, hi = lo;
    for (uint32_t k = 0u; k < 4u; ++k) {
        lo += __builtin_convertvector(loadV<S16x4>(s[k] + i), S32x4) * w[k];
        hi += __builtin_convertvector(loadV<S16x4>(s[k] + i + 4u), S32x4) * w[k];
    }
    const S16x4 a = __builtin_convertvector(lo >> 14, S16x4), b = __builtin_convertvector(hi >> 14, S16x4);
    return __builtin_shufflevector(a, b, 0, 1, 2, 3, 4, 5, 6, 7);
}

// `e` and `o` are the even and odd columns of four rows, `n` of each; they are joined. Rows of quads have only `e`.
static inline void blendRows(const int16_t *const e[4], const int16_t *const o[4], const int16_t t[4], uint32_t n, int16_t *out) {
    S32x4 w[4];
    for (uint32_t k = 0u; k < 4u; ++k) w[k] = S32x4{} + static_cast<int32_t>(t[k]);
    if (!o) {
        for (uint32_t i = 0u; i < n; i += 8u) storeV(out + i, blendVector(e, w, i));
        return;
    }
    for (uint32_t i = 0u; i < n; i += 8u) {
        const S16x8 a = blendVector(e, w, i), b = blendVector(o, w, i);
        storeV(out + 2u * i, __builtin_shufflevector(a, b, 0, 8, 1, 9, 2, 10, 3, 11));
        storeV(out + 2u * i + 8u, __builtin_shufflevector(a, b, 4, 12, 5, 13, 6, 14, 7, 15));
    }
}

// Resample one row: out[i] = sum of 4 neighbours from pos[i]. Four outputs at a time, the sums are pairwise adds.
static inline void resampleRow(const int16_t *src, const uint16_t *pos, const int16_t (*tap)[4], uint32_t n, int16_t *out) {
    for (uint32_t i = 0u; i < n; i += 4u) {
        S32x4 p[4];
        for (uint32_t k = 0u; k < 4u; ++k) {
            p[k] = __builtin_convertvector(loadV<S16x4>(src + pos[i + k]), S32x4) *
                   __builtin_convertvector(loadV<S16x4>(tap[i + k]), S32x4);
        }
        const S32x4 q0 = __builtin_shufflevector(p[0], p[1], 0, 2, 4, 6) + __builtin_shufflevector(p[0], p[1], 1, 3, 5, 7);
        const S32x4 q1 = __builtin_shufflevector(p[2], p[3], 0, 2, 4, 6) + __builtin_shufflevector(p[2], p[3], 1, 3, 5, 7);
        const S32x4 s  = __builtin_shufflevector(q0, q1, 0, 2, 4, 6) + __builtin_shufflevector(q0, q1, 1, 3, 5, 7);
        storeV(out + i, __builtin_convertvector((s + 8192) >> 14, S16x4));
    }
}

// The colour matrix of opd2515_isp::hd::shadeLinearRgb(), red, green and blue of `n` pixels. Each row adds up to 1024, so grey stays.
// Limited to white before, or what is burnt out in all three colours would not come out white.
constexpr int32_t kMatrixQ10[3][3] = { { 1331, -205, -102 }, { -128, 1280, -128 }, { -77, -205, 1306 } };
static inline void matrixRow(const int16_t *const in[3], uint32_t n, int16_t *const out[3]) {
    for (uint32_t i = 0u; i < n; i += 8u) {
        S32x4 lo[3], hi[3];
        for (uint32_t c = 0u; c < 3u; ++c) {
            const S16x8 v = clampTo(loadV<S16x8>(in[c] + i), kFloor, kWhite);
            lo[c] = __builtin_convertvector(__builtin_shufflevector(v, v, 0, 1, 2, 3), S32x4);
            hi[c] = __builtin_convertvector(__builtin_shufflevector(v, v, 4, 5, 6, 7), S32x4);
        }
        for (uint32_t c = 0u; c < 3u; ++c) {
            const int32_t *m = kMatrixQ10[c];
            const S16x4 a = __builtin_convertvector((lo[0] * m[0] + lo[1] * m[1] + lo[2] * m[2] + 512) >> 10, S16x4);
            const S16x4 b = __builtin_convertvector((hi[0] * m[0] + hi[1] * m[1] + hi[2] * m[2] + 512) >> 10, S16x4);
            storeV(out[c] + i, __builtin_shufflevector(a, b, 0, 1, 2, 3, 4, 5, 6, 7));
        }
    }
}

// Output curve, for 0..white: noise below black and what the filters make next to a hard edge is cut off here, and only here.
// `Step` is the distance between two results: 1 for a plain row, +-2 for the even or odd columns of a line. Table lookups cannot be done as vectors; four 16-bit values come out of one 64-bit load (tablet and test machine
// are both little endian).
template <int Step> static inline void curveRow(const uint8_t curve[4096], const int16_t *src, uint32_t n, uint8_t *dst) {
    const S16x4 zero = {}, top = zero + static_cast<int16_t>(kWhite);
    for (uint32_t i = 0u; i < n; i += 4u, dst += 4 * Step) {
        S16x4 s = loadV<S16x4>(src + i);
        s = (s < zero) ? zero : s;
        s = (s > top) ? top : s;
        const uint64_t v = loadV<uint64_t>(&s);
        dst[0]        = curve[(v >> 2) & 0xfffu];
        dst[Step]     = curve[(v >> 18) & 0xfffu];
        dst[2 * Step] = curve[(v >> 34) & 0xfffu];
        dst[3 * Step] = curve[(v >> 50) & 0xfffu];
    }
}

// The same sums as rgbToY() and rgbToCbCr(). In 16 bits and without their limits, which these weights cannot reach.
static inline void lumaRow(const uint8_t *__restrict r, const uint8_t *__restrict g, const uint8_t *__restrict b,
                           uint32_t n, uint8_t *__restrict y) {
    for (uint32_t i = 0u; i < n; ++i) {
        const uint16_t s = static_cast<uint16_t>(kBt709.yR * r[i] + kBt709.yG * g[i] + kBt709.yB * b[i] + 128);
        y[i] = static_cast<uint8_t>((s >> 8) + 16u);
    }
}

// Chroma of the mean of a 2x2 block. Rows `a` and `b` are the two lines, `uv` gets Cb, Cr, Cb, Cr ...
static inline void chromaRow(const uint8_t *const a[3], const uint8_t *const b[3], uint32_t n, uint8_t *__restrict uv) {
    const uint8_t *__restrict ra = a[0], *__restrict ga = a[1], *__restrict ba = a[2];
    const uint8_t *__restrict rb = b[0], *__restrict gb = b[1], *__restrict bb = b[2];
    constexpr int32_t kHalf = (128 << 8) + 128;
    for (uint32_t i = 0u; i < n; i += 2u) {
        const uint16_t r = static_cast<uint16_t>((ra[i] + ra[i + 1u] + rb[i] + rb[i + 1u] + 2u) >> 2);
        const uint16_t g = static_cast<uint16_t>((ga[i] + ga[i + 1u] + gb[i] + gb[i + 1u] + 2u) >> 2);
        const uint16_t u = static_cast<uint16_t>((ba[i] + ba[i + 1u] + bb[i] + bb[i + 1u] + 2u) >> 2);
        uv[i]      = static_cast<uint8_t>(static_cast<uint16_t>(kHalf + kBt709.cbR * r + kBt709.cbG * g + kBt709.cbB * u) >> 8);
        uv[i + 1u] = static_cast<uint8_t>(static_cast<uint16_t>(kHalf + kBt709.crR * r + kBt709.crG * g + kBt709.crB * u) >> 8);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// One slice of a frame

struct HdFrame {
    const uint8_t *raw;
    uint32_t       gainRQ10, gainBQ10;
    const uint8_t *curve;   // linear 14 bit >> 2 -> 8 bit
};

// Working memory of one slice. Too large for a stack; keep one per slice for the life of the stream.
struct HdScratch {
    alignas(64) int16_t raw[8][2][kHalfRow];    // [row][even/odd column]
    alignas(64) int16_t green[4][kHalfRow];
    alignas(64) int16_t diff[4][kHalfRow];
    alignas(64) int16_t rgb[4][3][2][kHalfRow]; // even/odd columns; quads: index 0 only
    alignas(64) int16_t wide[2u * kHalfRow];
    alignas(64) int16_t line[3][kMaxLine];
    alignas(64) uint8_t out[2][3][kMaxLine];
    alignas(64) uint8_t luma[2][kMaxLine];
    alignas(64) uint8_t chroma[kMaxLine];
    int32_t rawTag[8], greenTag[4], rgbTag[4];  // which row a slot holds, -1: none
};

class HdSlice {
public:
    HdSlice(const HdPlan &plan, const HdFrame &frame, HdScratch *s) : p_(plan), f_(frame), s_(s) {
        for (int32_t &t : s->rawTag) t = -1;
        for (int32_t &t : s->greenTag) t = -1;
        for (int32_t &t : s->rgbTag) t = -1;
        first_ = kPad + (p_.oneToOne ? p_.cropX / 2u : 0u);
        count_ = (p_.oneToOne ? p_.cropW : p_.rawW) / 2u;
    }

    // Lines 2 * pair and 2 * pair + 1 in RAW order.
    void renderPair(uint32_t pair, uint8_t *dstY, uint32_t strideY, uint8_t *dstUV, uint32_t strideUV) {
        const uint32_t n = p_.lineLen;
        uint32_t at[2];
        for (uint32_t k = 0u; k < 2u; ++k) {
            const uint32_t l = pair * 2u + k;
            at[k] = p_.flipOrder ? (p_.lineCount - 1u - l) : l;
            makeLine(l, s_->out[k]);
        }
        const uint8_t *a[3] = { s_->out[0][0], s_->out[0][1], s_->out[0][2] };
        const uint8_t *b[3] = { s_->out[1][0], s_->out[1][1], s_->out[1][2] };
        const uint32_t first = (at[0] < at[1]) ? at[0] : at[1];
        if (!p_.upright) {
            for (uint32_t k = 0u; k < 2u; ++k) {
                lumaRow(s_->out[k][0], s_->out[k][1], s_->out[k][2], n, dstY + static_cast<size_t>(at[k]) * strideY);
            }
            chromaRow(a, b, n, dstUV + static_cast<size_t>(first >> 1) * strideUV);
            return;
        }
        for (uint32_t k = 0u; k < 2u; ++k) lumaRow(s_->out[k][0], s_->out[k][1], s_->out[k][2], n, s_->luma[k]);
        chromaRow(a, b, n, s_->chroma);
        const uint8_t *left  = s_->luma[(at[0] < at[1]) ? 0 : 1];
        const uint8_t *right = s_->luma[(at[0] < at[1]) ? 1 : 0];
        uint8_t *y  = dstY + p_.offX + first;
        uint8_t *uv = dstUV + p_.offX + first;
        for (uint32_t i = 0u; i < n; i += 2u, y += 2u * static_cast<size_t>(strideY), uv += strideUV) {
            y[0] = left[i];
            y[1] = right[i];
            y[strideY]      = left[i + 1u];
            y[strideY + 1u] = right[i + 1u];
            uv[0] = s_->chroma[i];
            uv[1] = s_->chroma[i + 1u];
        }
    }

private:
    // Reflect at the frame edge. The parity stays, so a red row is replaced by a red row.
    int32_t mirrorY(int32_t y) const {
        const int32_t h = static_cast<int32_t>(p_.rawH);
        return (y < 0) ? -y : ((y >= h) ? (2 * h - 2 - y) : y);
    }

    // Even or odd columns of RAW row y (may lie up to 2 rows outside the frame).
    const int16_t *rawRow(int32_t yAny, uint32_t odd) {
        const int32_t y = mirrorY(yAny);
        const uint32_t slot = static_cast<uint32_t>(y) & 7u;
        int16_t *e = s_->raw[slot][0], *o = s_->raw[slot][1];
        if (s_->rawTag[slot] != y) {
            s_->rawTag[slot] = y;
            const bool red = (y & 1) != 0; // B G B G on even rows, G R G R on odd rows
            unpackRow(f_.raw + static_cast<size_t>(y) * p_.rawStride, p_.rawW, p_.blackLevel,
                      red ? kGreenGainQ10 : f_.gainBQ10, red ? f_.gainRQ10 : kGreenGainQ10, e + kPad, o + kPad);
            // Column -1 is column 1, column -2 is column 2 ...
            const uint32_t end = kPad + p_.rawW / 2u;
            e[kPad - 1u] = e[kPad + 1u];
            o[kPad - 1u] = o[kPad];
            o[kPad - 2u] = o[kPad + 1u];
            e[end]      = e[end - 1u];
            e[end + 1u] = e[end - 2u];
            o[end]      = o[end - 2u];
        }
        return odd ? o : e;
    }

    // Green at the red or blue sites of row y, and the difference colour - green. Returns the ring slot.
    uint32_t greenFor(int32_t yAny) {
        const int32_t y = mirrorY(yAny);
        const uint32_t slot = static_cast<uint32_t>(y) & 3u;
        if (s_->greenTag[slot] != y) {
            s_->greenTag[slot] = y;
            const uint32_t site = static_cast<uint32_t>(y) & 1u; // blue: even columns of even rows; red: odd of odd
            const uint32_t from = first_ - 1u;
            const int16_t *c     = rawRow(y, site) + from;
            const int16_t *known = rawRow(y, site ^ 1u) + from;
            greenRow(c, site ? known : known - 1, site ? known + 1 : known,
                     rawRow(y - 2, site) + from, rawRow(y + 2, site) + from,
                     rawRow(y - 1, site) + from, rawRow(y + 1, site) + from,
                     count_ + 2u, s_->green[slot] + from, s_->diff[slot] + from);
        }
        return slot;
    }

    // Three colours of source row y (a RAW row, or a row of quads). Returns the ring slot.
    uint32_t rgbFor(int32_t y) {
        const uint32_t slot = static_cast<uint32_t>(y) & 3u;
        if (s_->rgbTag[slot] == y) return slot;
        s_->rgbTag[slot] = y;
        int16_t (*out)[2][kHalfRow] = s_->rgb[slot];
        if (p_.quads) {
            const int16_t *b  = rawRow(2 * y, 0u),     *g0 = rawRow(2 * y, 1u);
            const int16_t *g1 = rawRow(2 * y + 1, 0u), *r  = rawRow(2 * y + 1, 1u);
            for (uint32_t i = kPad; i < kPad + count_; i += 8u) {
                storeV(out[0][0] + i, loadV<S16x8>(r + i));
                storeV(out[1][0] + i, (loadV<S16x8>(g0 + i) + loadV<S16x8>(g1 + i)) >> 1);
                storeV(out[2][0] + i, loadV<S16x8>(b + i));
            }
            return slot;
        }
        const uint32_t up = greenFor(y - 1), here = greenFor(y), down = greenFor(y + 1);
        const uint32_t site = static_cast<uint32_t>(y) & 1u, known = site ^ 1u;
        const uint32_t own = site ? 0u : 2u, other = 2u - own; // red on odd rows, blue on even rows
        const uint32_t i = first_;
        colourRow(rawRow(y, site) + i, s_->green[here] + i, rawRow(y, known) + i,
                  s_->diff[here] + i, s_->diff[up] + i, s_->diff[down] + i, site ? -1 : 1, count_,
                  out[own][site] + i, out[1][site] + i, out[other][site] + i,
                  out[own][known] + i, out[1][known] + i, out[other][known] + i);
        return slot;
    }

    void makeLine(uint32_t l, uint8_t (*out)[kMaxLine]) {
        const uint32_t n = p_.lineLen;
        if (p_.oneToOne) {
            int16_t (*c)[2][kHalfRow] = s_->rgb[rgbFor(static_cast<int32_t>(p_.cropY + l))];
            for (uint32_t odd = 0u; odd < 2u; ++odd) { // half a line fits into s_->line
                const int16_t *const in[3] = { c[0][odd] + first_, c[1][odd] + first_, c[2][odd] + first_ };
                int16_t *const to[3] = { s_->line[0] + odd * kHalfLine, s_->line[1] + odd * kHalfLine, s_->line[2] + odd * kHalfLine };
                matrixRow(in, count_, to);
            }
            for (uint32_t k = 0u; k < 3u; ++k) {
                const int16_t *e = s_->line[k], *o = e + kHalfLine;
                if (!p_.flipLine) {
                    curveRow<2>(f_.curve, e, count_, out[k]);
                    curveRow<2>(f_.curve, o, count_, out[k] + 1);
                } else {
                    curveRow<-2>(f_.curve, e, count_, out[k] + n - 1u);
                    curveRow<-2>(f_.curve, o, count_, out[k] + n - 2u);
                }
            }
            return;
        }
        uint32_t slot[4];
        for (uint32_t k = 0u; k < 4u; ++k) slot[k] = rgbFor(static_cast<int32_t>(p_.linePos[l] + k));
        for (uint32_t c = 0u; c < 3u; ++c) {
            const int16_t *e[4], *o[4];
            for (uint32_t k = 0u; k < 4u; ++k) {
                e[k] = s_->rgb[slot[k]][c][0] + kPad;
                o[k] = s_->rgb[slot[k]][c][1] + kPad;
            }
            blendRows(e, p_.quads ? nullptr : o, p_.lineTap[l], count_, s_->wide);
            resampleRow(s_->wide, p_.smpPos, p_.smpTap, n, s_->line[c]);
        }
        int16_t *const rgb[3] = { s_->line[0], s_->line[1], s_->line[2] };
        matrixRow(rgb, n, rgb);
        for (uint32_t c = 0u; c < 3u; ++c) curveRow<1>(f_.curve, s_->line[c], n, out[c]);
    }

    const HdPlan  &p_;
    const HdFrame &f_;
    HdScratch     *s_;
    uint32_t first_ = 0u, count_ = 0u; // needed columns, as indices into the half rows
};

// Black bars around an upright picture. Call once per frame, before or after the slices.
static inline void fillHdBars(const HdPlan &p, uint8_t *dstY, uint32_t strideY, uint8_t *dstUV, uint32_t strideUV) {
    if (p.fitW == p.dstW) return;
    const uint32_t right = p.offX + p.fitW;
    for (uint32_t y = 0u; y < p.dstH; ++y) {
        uint8_t *row = dstY + static_cast<size_t>(y) * strideY;
        std::memset(row, 16, p.offX);
        std::memset(row + right, 16, p.dstW - right);
        if ((y & 1u) != 0u) continue;
        row = dstUV + static_cast<size_t>(y >> 1) * strideUV;
        std::memset(row, 128, p.offX);
        std::memset(row + right, 128, p.dstW - right);
    }
}

// Colour sums for updateIspAwb(): one quad out of 8x8 of what is shown. Something coloured outside the
// picture must not tint it, and a change of the format must not change the tint.
static inline void sampleHdAwb(const HdPlan &p, const HdFrame &f, uint32_t slice, uint32_t slices, AwbAccum *out) {
    AwbAccum acc = {};
    const uint32_t rows = p.cropH / 16u;
    for (uint32_t j = rows * slice / slices; j < rows * (slice + 1u) / slices; ++j) {
        const uint8_t *r0 = f.raw + static_cast<size_t>(p.cropY + j * 16u) * p.rawStride, *r1 = r0 + p.rawStride;
        for (uint32_t x = p.cropX & ~3u; x + 4u <= p.cropX + p.cropW; x += 16u) {
            const uint8_t *a = r0 + x / 4u * 5u, *b = r1 + x / 4u * 5u;
            const uint32_t blue  = (static_cast<uint32_t>(a[0]) << 2) | (a[4] & 3u);
            const uint32_t gb    = (static_cast<uint32_t>(a[1]) << 2) | ((a[4] >> 2) & 3u);
            const uint32_t gr    = (static_cast<uint32_t>(b[0]) << 2) | (b[4] & 3u);
            const uint32_t red   = (static_cast<uint32_t>(b[1]) << 2) | ((b[4] >> 2) & 3u);
            const uint32_t green = (gb + gr) >> 1;
            acc.sumR += (red   > p.blackLevel) ? red   - p.blackLevel : 0u;
            acc.sumG += (green > p.blackLevel) ? green - p.blackLevel : 0u;
            acc.sumB += (blue  > p.blackLevel) ? blue  - p.blackLevel : 0u;
            acc.samples++;
        }
    }
    *out = acc;
}

// Render slice `slice` of `slices`. Slices write disjoint bytes and may run at the same time, each with its own scratch.
static inline void renderHdSlice(const HdPlan &p, const HdFrame &f, uint32_t slice, uint32_t slices, HdScratch *scratch,
                                 uint8_t *dstY, uint32_t strideY, uint8_t *dstUV, uint32_t strideUV, AwbAccum *awb) {
    const uint32_t pairs = p.lineCount / 2u;
    HdSlice s(p, f, scratch);
    for (uint32_t k = pairs * slice / slices; k < pairs * (slice + 1u) / slices; ++k) {
        s.renderPair(k, dstY, strideY, dstUV, strideUV);
    }
    sampleHdAwb(p, f, slice, slices, awb);
}

// Everything one stream needs, 571 KiB: keep one on the heap for the life of the stream.
constexpr uint32_t kHdSlices = 4u; // threads per frame

struct HdPipeline {
    HdPlan    plan;
    uint8_t   curve[4096];
    HdScratch scratch[kHdSlices];
    bool      planOk = false;
    uint32_t  planKey[8] = {};

    // The curve of opd2515_isp::hd::initHdIspState(), in finer steps: the sums made here lie between two values of the sensor.
    HdPipeline() {
        for (uint32_t i = 0u; i < 4096u; ++i) {
            const double x = static_cast<double>(i) / 4095.0;
            const double s = (x <= 0.0031308) ? (12.92 * x) : (1.055 * std::pow(x, 1.0 / 2.4) - 0.055);
            const double v = s - 0.032 * std::sin(2.0 * 3.14159265358979323846 * s);
            curve[i] = static_cast<uint8_t>(v * 255.0 + 0.5);
        }
    }

    // Rebuilds the filter tables only when something changed (a rotation of the tablet, another format).
    // false: this path cannot make the picture, take the other one.
    bool prepare(uint32_t rawW, uint32_t rawH, uint32_t rawStride, uint32_t blackLevel, uint32_t rotCwDeg, bool mirrorX,
                 uint32_t dstW, uint32_t dstH) {
        const uint32_t key[8] = { rawW, rawH, rawStride, blackLevel, rotCwDeg, mirrorX ? 1u : 0u, dstW, dstH };
        if (planOk && std::memcmp(key, planKey, sizeof(key)) == 0) return true;
        std::memcpy(planKey, key, sizeof(key));
        planOk = makeHdPlan(rawW, rawH, rawStride, blackLevel, rotCwDeg, mirrorX, dstW, dstH, &plan);
        return planOk;
    }

    HdFrame frame(const uint8_t *raw, const IspState &wb) const { return { raw, wb.gainRQ10, wb.gainBQ10, curve }; }
};

} // namespace opd2515_hd

#endif // OPD2515_RAW_HD_ISP_H
