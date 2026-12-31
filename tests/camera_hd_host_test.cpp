// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDRawHdIsp.h (1920x1080 and 1280x720 of the camera extension, made from every photosite).
//
// The expected pictures do not come from the code under test:
//   - scenes given by a formula say what every output pixel must show, through the published sRGB and BT.709 formulas
//     and the matrix and the S of the curve that opd2515_isp::hd has;
//   - lines and sines of known contrast check that the picture really has the detail its size promises;
//   - a plain per-pixel reference on an int array gives the bit-exact 1:1 picture, borders included;
//   - opd2515_isp::hd in OPDRaw10Isp.h, which makes the other sizes, gives the look and the orientation that must not change.
#include "../board/opd2515/package/Opd2515CameraProto.h"
#include "../tools/tablet/OPDCamera/OPDCameraFormatList.h"
#include "../tools/tablet/OPDCamera/OPDRawHdIsp.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace opd2515_cam;
using namespace opd2515_hd;
using opd2515_isp::initIspState;
using opd2515_isp::updateIspAwb;

static int gFail = 0;

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); \
        ++gFail; \
    } \
} while (0)

// ------------------------------------------------------------------------------------------------ helpers

constexpr double kPi = 3.14159265358979323846;

struct Raw {
    uint32_t w, h, stride, black;
    std::vector<uint8_t> bytes; // exactly stride * h, so that ASan sees any read past the last row
};

static uint32_t gSeed = 12345u;
static uint32_t rnd() { gSeed = gSeed * 1664525u + 1013904223u; return gSeed >> 8; }

// Pack a 10-bit Bayer image with MIPI RAW10: four high bytes, then the four low pairs.
template <class F> static Raw packRaw(uint32_t w, uint32_t h, uint32_t black, F value, uint32_t stride = 0u) {
    if (stride == 0u) stride = raw10Stride16(w);
    Raw r = { w, h, stride, black, std::vector<uint8_t>(static_cast<size_t>(stride) * h, 0u) };
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            const uint32_t v = value(x, y) & 1023u;
            uint8_t *g = r.bytes.data() + static_cast<size_t>(y) * stride + x / 4u * 5u;
            g[x % 4u] = static_cast<uint8_t>(v >> 2);
            g[4] = static_cast<uint8_t>(g[4] | ((v & 3u) << (2u * (x % 4u))));
        }
    }
    return r;
}
template <class F> static Raw rearRaw(F value)  { return packRaw(kRearBinW, kRearBinH, 64u, value); }
template <class F> static Raw frontRaw(F value) { return packRaw(kFrontBinW, kFrontBinH, 65u, value); }

// Which colour the sensor has at a photosite: 0 red, 1 green, 2 blue (BGGR).
static uint32_t colourAt(uint32_t x, uint32_t y) { return ((x ^ y) & 1u) ? 1u : ((y & 1u) ? 0u : 2u); }

struct Nv12 {
    uint32_t w, h, stride;
    std::vector<uint8_t> y, uv;
    Nv12(uint32_t w_, uint32_t h_)
        : w(w_), h(h_), stride(w_ + 32u), y(static_cast<size_t>(stride) * h, 0xeeu),
          uv(static_cast<size_t>(stride) * h / 2u, 0xeeu) {}
    int Y(uint32_t x, uint32_t row) const { return y[static_cast<size_t>(row) * stride + x]; }
    int Cb(uint32_t x, uint32_t row) const { return uv[static_cast<size_t>(row) * stride + 2u * x]; }
    int Cr(uint32_t x, uint32_t row) const { return uv[static_cast<size_t>(row) * stride + 2u * x + 1u]; }
    bool clean() const { // nothing written behind the end of a row
        for (uint32_t row = 0u; row < h; ++row) {
            for (uint32_t x = w; x < stride; ++x) {
                if (Y(x, row) != 0xee || uv[static_cast<size_t>(row / 2u) * stride + x] != 0xeeu) return false;
            }
        }
        return true;
    }
};

// Gains with which a raw value is the same for all three colours.
static IspState neutralGains() {
    IspState st = {};
    initIspState(&st);
    st.gainRQ10 = 1094u;
    st.gainBQ10 = 1094u;
    return st;
}

static bool render(HdPipeline &pipe, const Raw &r, uint32_t rot, bool mirror, const IspState &wb, uint32_t slices, Nv12 *out,
                   AwbAccum *awb = nullptr) {
    if (!pipe.prepare(r.w, r.h, r.stride, r.black, rot, mirror, out->w, out->h)) return false;
    const HdFrame f = pipe.frame(r.bytes.data(), wb);
    fillHdBars(pipe.plan, out->y.data(), out->stride, out->uv.data(), out->stride);
    AwbAccum total = {};
    for (uint32_t s = 0u; s < slices; ++s) {
        AwbAccum part = {};
        renderHdSlice(pipe.plan, f, s, slices, &pipe.scratch[s], out->y.data(), out->stride, out->uv.data(), out->stride, &part);
        total.sumR += part.sumR; total.sumG += part.sumG; total.sumB += part.sumB; total.samples += part.samples;
    }
    if (awb) *awb = total;
    return true;
}

static bool renderHd(const Raw &r, uint32_t rot, bool mirror, const IspState &wb, Nv12 *out,
                     uint32_t slices = kHdSlices, AwbAccum *awb = nullptr) {
    auto pipe = std::make_unique<HdPipeline>();
    return render(*pipe, r, rot, mirror, wb, slices, out, awb);
}

// The same picture as the camera extension makes for the other sizes, without the sharpening that follows on both ways.
static bool renderOther(const Raw &r, uint32_t rot, bool mirror, const IspState &gains, Nv12 *out, AwbAccum *awb = nullptr) {
    IspState st = gains;
    opd2515_isp::hd::initHdIspState(&st); // its curve
    st.gainRQ10 = gains.gainRQ10;
    st.gainBQ10 = gains.gainBQ10;
    std::vector<uint16_t> raw(static_cast<size_t>(r.w) * r.h);
    std::vector<uint8_t> rgb(raw.size() * 3u);
    AwbAccum all = {};
    opd2515_isp::hd::unpackRaw10Slice(r.bytes.data(), r.w, r.h, r.stride, r.black, raw.data(), 0u, r.h);
    opd2515_isp::hd::demosaicBayerToRgb888Slice(raw.data(), r.w, r.h, rgb.data(), 0u, r.h, &st, awb ? awb : &all);
    return opd2515_isp::hd::scaleRotateRgb888ToNv12Slice(rgb.data(), r.w, r.h, rot, out->y.data(), out->stride, out->uv.data(), out->stride,
                                                         out->w, out->h, 0u, out->h, mirror);
}

// sRGB with a gentle S
static double curve(double x) {
    const double s = x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1.0 / 2.4) - 0.055;
    return s - 0.032 * std::sin(2.0 * kPi * s);
}
static double lightFor(double value) { // the light for a value of the curve, which only rises
    double lo = 0.0, hi = 1.0;
    for (int k = 0; k < 40; ++k) (curve((lo + hi) / 2.0) < value ? lo : hi) = (lo + hi) / 2.0;
    return (lo + hi) / 2.0;
}

// Linear light 0..1 of a raw value with neutralGains().
static double lightOf(double aboveBlack) { return aboveBlack * 1094.0 / 1024.0 / 1023.0; }

// BT.709 video range as published (Kr 0.2126, Kb 0.0722), from linear RGB.
struct Yuv { double y, cb, cr; };
static Yuv bt709(const double lin[3]) {
    const double red = lin[0], green = lin[1], blue = lin[2];
    const auto made = [](double v) { return curve(std::max(0.0, std::min(1.0, v / 1024.0))); };
    const double r = made(1331.0 * red - 205.0 * green - 102.0 * blue), g = made(-128.0 * red + 1280.0 * green - 128.0 * blue),
                 b = made(-77.0 * red - 205.0 * green + 1306.0 * blue);
    const double l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    return { 16.0 + 219.0 * l, 128.0 + 224.0 * (b - l) / 1.8556, 128.0 + 224.0 * (r - l) / 1.5748 };
}

struct Cam { uint32_t w, h, black; bool mirror; };
constexpr Cam kCams[2] = { { kFrontBinW, kFrontBinH, 65u, true }, { kRearBinW, kRearBinH, 64u, false } };
constexpr uint32_t kTurns[4] = { 0u, 90u, 180u, 270u };

// The sizes of a camera that this file makes. 1920x1080 is only in the list of the rear camera.
struct Size { uint32_t w, h; };
static std::vector<Size> hdFormats(uint32_t rawW, uint32_t rawH) {
    uint32_t dims[5][2] = {};
    std::vector<Size> hd;
    const uint32_t n = opdcamera::opdCameraHdFormatOrder(rawW * 2u, rawH * 2u, rawW, rawH, rawW == kRearBinW, dims);
    for (uint32_t i = 0u; i < n; ++i) if (isHdFormat(dims[i][0], dims[i][1])) hd.push_back({ dims[i][0], dims[i][1] });
    return hd;
}

// ------------------------------------------------------------------------------------------------ tests

static void testFormats() {
    EXPECT_TRUE(hdFormats(kRearBinW, kRearBinH).size() == 2u);
    EXPECT_TRUE(hdFormats(kFrontBinW, kFrontBinH).size() == 1u); // the front window is only 1632 wide
    EXPECT_TRUE(isHdFormat(1920u, 1080u) && isHdFormat(1280u, 720u));
    EXPECT_TRUE(!isHdFormat(640u, 480u) && !isHdFormat(kRearBinW, kRearBinH) && !isHdFormat(kRearFullW, kRearFullH));
    EXPECT_TRUE(opd2515_isp::formatIsBt709(1080u) && opd2515_isp::formatIsBt709(720u)); // this file knows only BT.709
}

// Flat scenes: both ways, the formulas, every rotation. Changing the format must not change the look.
static void testFlatScenesLookTheSame() {
    // Above black, red, green, blue.
    const uint32_t scenes[][3] = {
        { 0u, 0u, 0u }, { 12u, 12u, 12u }, { 40u, 40u, 40u }, { 120u, 120u, 120u }, { 300u, 300u, 300u },
        { 600u, 600u, 600u }, { 958u, 958u, 958u }, { 635u, 235u, 85u }, { 90u, 400u, 130u }, { 60u, 180u, 700u },
        { 500u, 520u, 60u }, { 958u, 100u, 480u }, { 130u, 610u, 640u } };
    for (const auto &s : scenes) {
        const double lin[3] = { std::min(1.0, lightOf(s[0])), std::min(1.0, lightOf(s[1])), std::min(1.0, lightOf(s[2])) };
        const Yuv want = bt709(lin);
        for (const Cam &c : kCams) {
            const Raw r = packRaw(c.w, c.h, c.black, [&](uint32_t x, uint32_t y) { return s[colourAt(x, y)] + c.black; });
            for (const Size f : hdFormats(c.w, c.h)) {
                for (const uint32_t rot : { 0u, 90u }) {
                    Nv12 hd(f.w, f.h), old(f.w, f.h);
                    IspState st = neutralGains();
                    EXPECT_TRUE(renderHd(r, rot, c.mirror, st, &hd));
                    EXPECT_TRUE(renderOther(r, rot, c.mirror, st, &old));
                    const uint32_t x = f.w / 4u, y = f.h / 4u;
                    const int a[3] = { hd.Y(2u * x, 2u * y), hd.Cb(x, y), hd.Cr(x, y) };
                    const int b[3] = { old.Y(2u * x, 2u * y), old.Cb(x, y), old.Cr(x, y) };
                    const bool ok = std::fabs(a[0] - want.y) < 1.2 && std::fabs(a[1] - want.cb) < 1.2 && std::fabs(a[2] - want.cr) < 1.2;
                    const bool same = std::abs(a[0] - b[0]) <= 2 && std::abs(a[1] - b[1]) <= 2 && std::abs(a[2] - b[2]) <= 2;
                    if (!ok || !same) {
                        std::fprintf(stderr, "%u %u %u in %ux%u rot %u: %d %d %d, other sizes %d %d %d, formula %.1f %.1f %.1f\n",
                                     s[0], s[1], s[2], f.w, f.h, rot, a[0], a[1], a[2], b[0], b[1], b[2], want.y, want.cb, want.cr);
                    }
                    EXPECT_TRUE(ok);
                    EXPECT_TRUE(same);
                }
            }
        }
    }
}

// The two greens of a quad may differ a little on a real sensor. An upright picture shows their mean, also when it is made of quads.
static void testUprightTakesBothGreens() {
    const Raw r = rearRaw([](uint32_t x, uint32_t y) { return 64u + (colourAt(x, y) != 1u ? 320u : ((y & 1u) ? 340u : 300u)); });
    const double grey[3] = { lightOf(320.0), lightOf(320.0), lightOf(320.0) };
    for (const Size f : hdFormats(r.w, r.h)) {
        Nv12 p(f.w, f.h);
        EXPECT_TRUE(renderHd(r, 90u, false, neutralGains(), &p));
        EXPECT_TRUE(std::fabs(p.Y(f.w / 2u, f.h / 2u) - bt709(grey).y) < 1.2);
    }
}

// The white balance settles on the tint of the scene. A lying picture does not show the strong colour above and below it, which must
// not count then.
static void testWhiteBalance() {
    for (const Cam &c : kCams) {
        for (const bool edges : { false, true }) {
            const Raw r = packRaw(c.w, c.h, c.black, [&](uint32_t x, uint32_t y) -> uint32_t {
                const uint32_t k = colourAt(x, y);
                const uint32_t edge = (c.h - c.w * 9u / 16u) / 2u - 16u;
                if (edges && (y < edge || y >= c.h - edge)) return c.black + (k == 0u ? 800u : 40u);
                const uint32_t light = 200u + 300u * x / c.w;
                return c.black + (k == 0u ? light * 5u / 4u : (k == 1u ? light : light * 3u / 5u));
            });
            for (const Size f : hdFormats(c.w, c.h)) {
                for (const uint32_t rot : kTurns) {
                    if (edges && rot % 180u != 0u) continue; // an upright picture shows them too
                    IspState hd = {}, other = {};
                    initIspState(&hd);
                    initIspState(&other);
                    Nv12 p(f.w, f.h);
                    AwbAccum a = {}, b = {};
                    EXPECT_TRUE(renderHd(r, rot, c.mirror, hd, &p, kHdSlices, &a));
                    EXPECT_TRUE(renderOther(r, rot, c.mirror, other, &p, &b));
                    EXPECT_TRUE(a.samples > 5000u);
                    for (int frame = 0; frame < 60; ++frame) { // the sums are those before the gains, so they stay
                        updateIspAwb(&hd, a);
                        updateIspAwb(&other, b);
                    }
                    EXPECT_TRUE(std::fabs(hd.gainRQ10 - 1094.0 * 4.0 / 5.0) < 16.0); // the tint is 5/4 and 3/5
                    EXPECT_TRUE(std::fabs(hd.gainBQ10 - 1094.0 * 5.0 / 3.0) < 24.0);
                    if (edges) continue; // the other way looks at the whole frame
                    const bool same = std::fabs(1.0 * hd.gainRQ10 / other.gainRQ10 - 1.0) < 0.01 &&
                                      std::fabs(1.0 * hd.gainBQ10 / other.gainBQ10 - 1.0) < 0.01;
                    if (!same) {
                        std::fprintf(stderr, "%ux%u rot %u: red %u blue %u, other sizes %u %u\n", f.w, f.h, rot, hd.gainRQ10, hd.gainBQ10,
                                     other.gainRQ10, other.gainBQ10);
                    }
                    EXPECT_TRUE(same);
                }
            }
        }
    }
}

// A smooth scene given by a formula: what every pixel must show, for each camera, format and rotation. This covers the
// framing, the direction, the place of the two bars and the colours.
static void sceneAt(double u, double v, double c[3]) {
    const double base = 0.15 + 0.5 * u + 0.25 * v + 0.05 * std::sin(u * 40.0) * std::cos(v * 23.0);
    c[0] = base * (0.6 + 0.4 * v);
    c[1] = base;
    c[2] = base * (1.0 - 0.5 * u);
}

static void testAgainstFormula() {
    for (const Cam &c : kCams) {
        const Raw r = packRaw(c.w, c.h, c.black, [&](uint32_t x, uint32_t y) {
            double s[3];
            sceneAt((x + 0.5) / c.w, (y + 0.5) / c.h, s);
            return static_cast<uint32_t>(c.black + 900.0 * s[colourAt(x, y)] + 0.5);
        });
        for (const Size f : hdFormats(c.w, c.h)) {
            for (const uint32_t rot : kTurns) {
                Nv12 out(f.w, f.h);
                EXPECT_TRUE(renderHd(r, rot, c.mirror, neutralGains(), &out));
                EXPECT_TRUE(out.clean());
                const bool turn = rot == 90u || rot == 270u;
                double left = 0.0, fit = f.w, showW = 1.0, showH = 1.0; // part of the sensor that is shown
                if (turn) {
                    fit  = std::floor(static_cast<double>(f.h) * c.h / c.w / 2.0) * 2.0;
                    left = std::floor((f.w - fit) / 4.0) * 2.0;
                } else if (f.w == 1920u) {
                    showW = 1920.0 / c.w; // photosite for pixel
                    showH = 1080.0 / c.h;
                } else {
                    showH = static_cast<double>(c.w) * f.h / f.w / c.h;
                }
                auto expected = [&](double x, double y) {
                    double u = (x - left) / fit, v = y / f.h;
                    if (c.mirror) u = 1.0 - u;
                    double a = u, b = v; // turned back to the sensor
                    if (rot == 90u)  { a = v;       b = 1.0 - u; }
                    if (rot == 180u) { a = 1.0 - u; b = 1.0 - v; }
                    if (rot == 270u) { a = 1.0 - v; b = u; }
                    double s[3];
                    sceneAt(0.5 + (a - 0.5) * showW, 0.5 + (b - 0.5) * showH, s);
                    for (double &k : s) k = lightOf(900.0 * k);
                    return bt709(s);
                };
                double worst = 0.0, sum = 0.0;
                uint32_t n = 0u, bars = 0u;
                for (uint32_t y = 0u; y < f.h; ++y) {
                    for (uint32_t x = 0u; x < f.w; ++x) {
                        if (x < left || x >= left + fit) {
                            bars += out.Y(x, y) != 16 || out.Cb(x / 2u, y / 2u) != 128 || out.Cr(x / 2u, y / 2u) != 128;
                            continue;
                        }
                        if (x % 7u != 0u && x != static_cast<uint32_t>(left + fit) - 1u) continue;
                        double d = std::fabs(out.Y(x, y) - expected(x + 0.5, y + 0.5).y);
                        const Yuv block = expected((x & ~1u) + 1.0, (y & ~1u) + 1.0);
                        d = std::max(d, std::fabs(out.Cb(x / 2u, y / 2u) - block.cb));
                        d = std::max(d, std::fabs(out.Cr(x / 2u, y / 2u) - block.cr));
                        worst = std::max(worst, d);
                        sum += d;
                        ++n;
                    }
                }
                if (!(worst < 1.3 && sum / n < 0.6) || bars != 0u) {
                    std::fprintf(stderr, "%ux%u from %ux%u rot %u: worst %.2f mean %.2f, %u wrong in the bars\n", f.w, f.h, c.w, c.h, rot,
                                 worst, sum / n, bars);
                }
                EXPECT_TRUE(worst < 1.3 && sum / n < 0.6);
                EXPECT_TRUE(bars == 0u);
            }
        }
    }
}

// The orientation of opd2515_isp::hd is what users have today. Both ways must show the same scene the same way round.
static void testOrientationUnchanged() {
    for (const Cam &c : kCams) {
        const Raw r = packRaw(c.w, c.h, c.black, [&](uint32_t x, uint32_t y) -> uint32_t {
            const bool l = x < c.w * 2u / 5u, t = y < c.h * 2u / 5u; // four unequal areas with different levels
            return l ? (t ? 900u : 300u) : (t ? 150u : c.black);
        });
        for (const Size f : hdFormats(c.w, c.h)) {
            for (const uint32_t rot : kTurns) {
                for (const bool mirror : { false, true }) {
                    IspState st = neutralGains();
                    Nv12 old(f.w, f.h), hd(f.w, f.h);
                    EXPECT_TRUE(renderOther(r, rot, mirror, st, &old));
                    EXPECT_TRUE(renderHd(r, rot, mirror, neutralGains(), &hd));
                    uint32_t differ = 0u;
                    for (uint32_t y = 0u; y < f.h; ++y) {
                        for (uint32_t x = 0u; x < f.w; ++x) differ += std::abs(old.Y(x, y) - hd.Y(x, y)) > 3;
                    }
                    // Only the borders between the areas may differ; the 1:1 cut-out moves them by up to 4 % of the size.
                    const uint32_t most = f.w * f.h / ((f.w == 1920u && rot % 180u == 0u) ? 25u : 100u);
                    if (differ > most) std::fprintf(stderr, "rot %u mirror %d %ux%u: %u differ\n", rot, mirror, f.w, f.h, differ);
                    EXPECT_TRUE(differ <= most);
                }
            }
        }
    }
}

// The method of the header, pixel by pixel on an int array.
class Reference {
public:
    Reference(const Raw &r, const IspState &wb) : w_(static_cast<int>(r.w)), h_(static_cast<int>(r.h)),
          v_(static_cast<size_t>(r.w) * r.h), g_(v_.size()) {
        const uint32_t gain[3] = { wb.gainRQ10, 1094u, wb.gainBQ10 };
        for (int y = 0; y < h_; ++y) {
            for (int x = 0; x < w_; ++x) {
                const uint32_t ux = static_cast<uint32_t>(x), uy = static_cast<uint32_t>(y);
                const int p = static_cast<int>(raw10UnpackPixel(r.bytes.data() + static_cast<size_t>(y) * r.stride, ux));
                const double a = (p - static_cast<int>(r.black)) * static_cast<double>(gain[colourAt(ux, uy)]) / 64.0;
                v_[at(x, y)] = clamp(static_cast<int>(std::floor(a)));
            }
        }
        for (int y = 0; y < h_; ++y) for (int x = 0; x < w_; ++x) g_[at(x, y)] = green(x, y);
    }
    // 14-bit linear R, G, B at a photosite, below 0 for noise under the black level.
    void rgb(int x, int y, int out[3]) const {
        const int g = G(x, y);
        out[1] = g;
        if ((x ^ y) & 1) { // green site: one colour left and right, the other above and below
            out[(y & 1) ? 0 : 2] = clamp(g + ((K(x - 1, y) + K(x + 1, y)) >> 1));
            out[(y & 1) ? 2 : 0] = clamp(g + ((K(x, y - 1) + K(x, y + 1)) >> 1));
        } else {
            const int left  = (K(x - 1, y - 1) + K(x - 1, y + 1)) >> 1;
            const int right = (K(x + 1, y - 1) + K(x + 1, y + 1)) >> 1;
            out[(y & 1) ? 0 : 2] = V(x, y);
            out[(y & 1) ? 2 : 0] = clamp(g + ((left + right) >> 1));
        }
    }
private:
    static int clamp(int v) { return std::max(-4096, std::min(16383, v)); }   // noise below black stays
    static int refl(int i, int n) { return i < 0 ? -i : (i >= n ? 2 * n - 2 - i : i); }
    size_t at(int x, int y) const { return static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x); }
    int V(int x, int y) const { return v_[at(refl(x, w_), refl(y, h_))]; }
    int G(int x, int y) const { return g_[at(refl(x, w_), refl(y, h_))]; }
    int K(int x, int y) const { return std::max(-16383, std::min(16383, V(x, y) - G(x, y))); }
    int green(int x, int y) const {
        const int c = V(x, y);
        if ((x ^ y) & 1) return c;
        const int lapH = c - ((V(x - 2, y) + V(x + 2, y)) >> 1), lapV = c - ((V(x, y - 2) + V(x, y + 2)) >> 1);
        const int gradH = std::abs(V(x - 1, y) - V(x + 1, y)) + 2 * std::abs(lapH);
        const int gradV = std::abs(V(x, y - 1) - V(x, y + 1)) + 2 * std::abs(lapV);
        const int h = ((V(x - 1, y) + V(x + 1, y)) >> 1) + (lapH >> 1);
        const int v = ((V(x, y - 1) + V(x, y + 1)) >> 1) + (lapV >> 1);
        if (gradH + 64 < gradV - gradV / 4) return clamp(h);
        if (gradV + 64 < gradH - gradH / 4) return clamp(v);
        return clamp(h + ((v - h) >> 1));
    }
    int w_, h_;
    std::vector<int> v_, g_;
};

static Raw noiseAndEdges(uint32_t w, uint32_t h, uint32_t black) {
    return packRaw(w, h, black, [=](uint32_t x, uint32_t y) -> uint32_t {
        if (y < h / 4u) return rnd() & 1023u;                                        // full-range noise
        if (y < h / 2u) return (x / 7u + y / 5u) % 2u ? 900u : 80u;                  // hard corners
        if (y < h * 3u / 4u) return 64u + ((x + 2u * y) / 3u) % 900u + (rnd() & 7u); // slopes with a little noise
        return ((x * 3u + y) / 40u) % 2u ? 1023u : (rnd() & 127u);                   // clipped next to dark
    });
}

static void compareExact(const Raw &r, uint32_t rot, bool mirror, uint32_t dstW, uint32_t dstH, uint32_t slices) {
    IspState wb = neutralGains();
    wb.gainRQ10 = 1700u;
    wb.gainBQ10 = 1900u;
    const Reference ref(r, wb);
    Nv12 out(dstW, dstH);
    EXPECT_TRUE(renderHd(r, rot, mirror, wb, &out, slices));
    EXPECT_TRUE(out.clean());
    const uint32_t cx = (r.w - dstW) / 2u, cy = (r.h - dstH) / 2u;
    const bool flipX = mirror != (rot == 180u);
    std::vector<int> enc(static_cast<size_t>(dstW) * dstH * 3u);
    for (uint32_t y = 0u; y < dstH; ++y) {
        for (uint32_t x = 0u; x < dstW; ++x) {
            int c[3];
            const uint32_t sx = cx + (flipX ? dstW - 1u - x : x), sy = cy + (rot == 180u ? dstH - 1u - y : y);
            ref.rgb(static_cast<int>(sx), static_cast<int>(sy), c);
            int *e = &enc[(static_cast<size_t>(y) * dstW + x) * 3u];
            const double red = c[0], green = c[1], blue = c[2];
            const double m[3] = { 1331.0 * red - 205.0 * green - 102.0 * blue, -128.0 * red + 1280.0 * green - 128.0 * blue,
                                  -77.0 * red - 205.0 * green + 1306.0 * blue };
            for (uint32_t k = 0u; k < 3u; ++k) {
                const int v = std::max(0, std::min(16383, static_cast<int>(std::floor(m[k] / 1024.0 + 0.5))));
                e[k] = static_cast<int>(255.0 * curve((v >> 2) / 4095.0) + 0.5);
            }
        }
    }
    uint32_t badY = 0u, badC = 0u;
    for (uint32_t y = 0u; y < dstH; ++y) {
        for (uint32_t x = 0u; x < dstW; ++x) {
            const int *e = &enc[(static_cast<size_t>(y) * dstW + x) * 3u];
            badY += out.Y(x, y) != 16 + ((47 * e[0] + 157 * e[1] + 16 * e[2] + 128) >> 8);
        }
    }
    for (uint32_t y = 0u; y < dstH; y += 2u) {
        for (uint32_t x = 0u; x < dstW; x += 2u) {
            int m[3];
            for (uint32_t k = 0u; k < 3u; ++k) {
                const size_t a = (static_cast<size_t>(y) * dstW + x) * 3u + k, b = a + static_cast<size_t>(dstW) * 3u;
                m[k] = (enc[a] + enc[a + 3u] + enc[b] + enc[b + 3u] + 2) >> 2;
            }
            const int cb = 128 + static_cast<int>(std::floor((112 * m[2] - 26 * m[0] - 86 * m[1] + 128) / 256.0));
            const int cr = 128 + static_cast<int>(std::floor((112 * m[0] - 102 * m[1] - 10 * m[2] + 128) / 256.0));
            badC += out.Cb(x / 2u, y / 2u) != cb || out.Cr(x / 2u, y / 2u) != cr;
        }
    }
    if (badY || badC) {
        std::fprintf(stderr, "rot %u mirror %d %ux%u: %u luma, %u chroma differ\n", rot, mirror, dstW, dstH, badY, badC);
    }
    EXPECT_TRUE(badY == 0u);
    EXPECT_TRUE(badC == 0u);
}

static void testExactOneToOne() {
    const Raw rear = noiseAndEdges(kRearBinW, kRearBinH, 64u);
    compareExact(rear, 0u, false, 1920u, 1080u, 4u);
    compareExact(rear, 180u, false, 1920u, 1080u, 3u);
    // A frame of just this size, so that the mirrored borders on all four sides are covered.
    const Raw small = noiseAndEdges(1280u, 720u, 65u);
    for (const uint32_t rot : { 0u, 180u }) for (const bool m : { false, true }) compareExact(small, rot, m, 1280u, 720u, 4u);
    compareExact(noiseAndEdges(1280u, 720u, 600u), 0u, false, 1280u, 720u, 4u); // no such sensor, but nothing may wrap around
}

// Grey lines two photosites wide (dark, dark, bright, bright). 1920x1080 must show them at full contrast.
static double lineContrast(const Nv12 &p, bool vertical) {
    double sum = 0.0;
    uint32_t n = 0u;
    for (uint32_t y = p.h / 2u - 100u; y < p.h / 2u + 100u; y += 8u) {
        for (uint32_t x = p.w / 2u - 200u; x < p.w / 2u + 200u; x += 8u) {
            int lo = 255, hi = 0;
            for (uint32_t k = 0u; k < 8u; ++k) {
                const int v = vertical ? p.Y(x, y + k) : p.Y(x + k, y);
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
            sum += hi - lo;
            ++n;
        }
    }
    return sum / n / 219.0;
}

static void testFullHdShowsFineLines() {
    const double full = curve(lightOf(536.0)) - curve(lightOf(36.0));
    for (const bool vertical : { false, true }) {
        for (uint32_t phase = 0u; phase < 2u; ++phase) {
            const Raw r = rearRaw([=](uint32_t x, uint32_t y) { return (((vertical ? y : x) + phase) & 2u) ? 600u : 100u; });
            Nv12 hd(1920u, 1080u);
            EXPECT_TRUE(renderHd(r, 0u, false, neutralGains(), &hd));
            const double a = lineContrast(hd, vertical) / full;
            if (!(a > 0.90 && a < 1.15)) std::fprintf(stderr, "vertical %d phase %u: %.3f of the contrast\n", vertical, phase, a);
            EXPECT_TRUE(a > 0.90 && a < 1.15);
        }
    }
}

// A grey sine of known contrast. "Wrong" is everything in the picture that is not that sine: steps, jagged edges, aliasing. Both as a
// part of the true contrast, in linear light.
struct Sine { double kept, wrong, moved; };
static Sine sineOf(const Nv12 &p, double step, double scale, double edge, bool down) {
    double a = 0.0, b = 0.0, mean = 0.0, rest = 0.0;
    constexpr uint32_t kSide = 300u;
    constexpr double kCount = 1.0 * kSide * kSide;
    std::vector<double> light(256u);
    for (int v = 0; v < 256; ++v) light[static_cast<size_t>(v)] = lightFor((v - 16) / 219.0) / lightOf(1.0);
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t y = 200u; y < 200u + kSide; ++y) {
            for (uint32_t x = p.w / 2u - kSide / 2u; x < p.w / 2u + kSide / 2u; ++x) {
                const double v = light[static_cast<size_t>(p.Y(x, y))];
                const double phase = step * (((down ? y : x) + 0.5) * scale + edge);
                if (pass == 0) {
                    a += v * std::sin(phase) * 2.0 / kCount;
                    b += v * std::cos(phase) * 2.0 / kCount;
                    mean += v / kCount;
                } else {
                    const double d = v - mean - a * std::sin(phase) - b * std::cos(phase);
                    rest += d * d;
                }
            }
        }
    }
    return { std::hypot(a, b) / 250.0, std::sqrt(2.0 * rest / kCount) / 250.0, std::fabs(b) / std::fabs(a) };
}
static Raw sineRaw(const Cam &c, double step, bool vertical) {
    return packRaw(c.w, c.h, c.black, [=](uint32_t x, uint32_t y) {
        return static_cast<uint32_t>(std::lround(400.0 + 250.0 * std::sin(step * ((vertical ? y : x) + 0.5))));
    });
}

// 1280x720 lying: 0.30 periods per output pixel.
static void testHdKeepsFineSines() {
    for (const Cam &c : kCams) {
        for (const bool vertical : { false, true }) {
            const double scale = c.w / 1280.0, step = 0.30 * 2.0 * kPi / scale;
            const double edge = vertical ? (c.h - 720.0 * scale) / 2.0 : 0.0; // rows cut off above the picture
            Nv12 p(1280u, 720u);
            EXPECT_TRUE(renderHd(sineRaw(c, step, vertical), 0u, false, neutralGains(), &p));
            const Sine s = sineOf(p, step, scale, edge, vertical);
            const bool good = s.kept > 0.70 && s.kept < 1.05 && s.wrong < 0.06 && s.moved < 0.03;
            if (!good) std::fprintf(stderr, "from %ux%u vertical %d: kept %.2f, wrong %.2f, moved %.2f\n", c.w, c.h, vertical, s.kept, s.wrong, s.moved);
            EXPECT_TRUE(good);
        }
    }
}

// 1920x1080: 0.45 periods per photosite, nearly the finest the sensor can show. Lying it must all be there; the reduced copy has lost
// more than half of it. Upright the picture has 1080 pixels for 2104 photosites: 0.40 periods per output pixel, which quads would lose.
static void testFullHdIsSharp() {
    const Cam &c = kCams[1];
    for (const bool vertical : { false, true }) {
        const double step = 0.45 * 2.0 * kPi, edge = vertical ? (c.h - 1080.0) / 2.0 : (c.w - 1920.0) / 2.0;
        const Raw r = sineRaw(c, step, vertical);
        Nv12 p(1920u, 1080u), old(1920u, 1080u);
        EXPECT_TRUE(renderHd(r, 0u, false, neutralGains(), &p));
        EXPECT_TRUE(renderOther(r, 0u, false, neutralGains(), &old));
        const double reduced = c.w / 1920.0;
        const Sine a = sineOf(p, step, 1.0, edge, vertical);
        const Sine b = sineOf(old, step, reduced, vertical ? (c.h - 1080.0 * reduced) / 2.0 : 0.0, vertical);
        if (!(a.kept > 0.90 && a.kept < 1.10 && a.wrong < 0.10 && b.kept < 0.50)) {
            std::fprintf(stderr, "1:1 vertical %d: kept %.2f, wrong %.2f, reduced %.2f\n", vertical, a.kept, a.wrong, b.kept);
        }
        EXPECT_TRUE(a.kept > 0.90 && a.kept < 1.10 && a.wrong < 0.10);
        EXPECT_TRUE(b.kept < 0.50);

        const double scale = c.w / 1080.0, fine = 0.40 * 2.0 * kPi / scale; // along the rows of the sensor, or across them
        Nv12 up(1920u, 1080u);
        EXPECT_TRUE(renderHd(sineRaw(c, fine, vertical), 270u, false, neutralGains(), &up));
        const double left = (1920.0 - 800.0) / 2.0;
        const Sine u = vertical ? sineOf(up, fine, c.h / 800.0, -left * c.h / 800.0, false) : sineOf(up, -fine, scale, -static_cast<double>(c.w), true);
        if (!(u.kept > 0.55 && u.wrong < 0.10)) std::fprintf(stderr, "upright vertical %d: kept %.2f, wrong %.2f\n", vertical, u.kept, u.wrong);
        EXPECT_TRUE(u.kept > 0.55 && u.wrong < 0.10);
    }
}

// The filter has negative taps, so a full black-to-white edge overshoots. It must be cut off, not wrap around: bars 50
// photosites wide have as many edges in the picture as on the sensor, and nearly nothing between black and white.
static void testHardEdges() {
    for (const bool turn : { false, true }) {
        for (const bool vertical : { false, true }) {
            const Raw r = rearRaw([=](uint32_t x, uint32_t y) { return ((vertical ? y : x) / 50u) % 2u ? 1023u : 0u; });
            Nv12 p(1280u, 720u);
            EXPECT_TRUE(renderHd(r, turn ? 90u : 0u, false, neutralGains(), &p));
            const bool down = turn != vertical; // the direction across the bars in the picture
            const uint32_t from = turn ? 374u : 0u, to = turn ? 374u + 532u : 1280u;
            const uint32_t edges = vertical ? (turn ? 31u : 24u) : 42u; // upright: all 1560 rows, lying: rows 188.25 to 1371.75
            uint32_t wrongLines = 0u, between = 0u;
            for (uint32_t l = down ? from : 0u; l < (down ? to : 720u); ++l) {
                uint32_t crossed = 0u;
                int last = -1;
                for (uint32_t i = down ? 0u : from; i < (down ? 720u : to); ++i) {
                    const int v = down ? p.Y(l, i) : p.Y(i, l);
                    between += v > 17 && v < 234;
                    crossed += last >= 0 && (v > 125) != (last > 125);
                    last = v;
                }
                wrongLines += crossed != edges;
            }
            const uint32_t all = (to - from) * 720u;
            if (wrongLines != 0u || between > all * 18u / 100u) {
                std::fprintf(stderr, "turn %d vertical %d: %u wrong lines, %u between\n", turn, vertical, wrongLines, between);
            }
            EXPECT_TRUE(wrongLines == 0u);
            EXPECT_TRUE(between <= all * 18u / 100u);
        }
    }
}

// A sharp grey scene must stay close to grey: false colours at edges are the price of a bad method.
static void testFalseColour() {
    const Raw r = rearRaw([](uint32_t x, uint32_t y) {
        const double e = std::cos(0.2) * x + std::sin(0.2) * y; // slanted bars, 12 photosites wide
        return std::fmod(e, 24.0) < 12.0 ? 700u : 150u;
    });
    double mean[2] = {};
    for (int hd = 0; hd < 2; ++hd) {
        Nv12 p(1920u, 1080u);
        EXPECT_TRUE(hd ? renderHd(r, 0u, false, neutralGains(), &p) : renderOther(r, 0u, false, neutralGains(), &p));
        for (uint32_t y = 0u; y < 540u; ++y) {
            for (uint32_t x = 0u; x < 960u; ++x) mean[hd] += (std::abs(p.Cb(x, y) - 128) + std::abs(p.Cr(x, y) - 128)) / (540.0 * 960.0);
        }
    }
    if (!(mean[1] < 5.0 && mean[1] < mean[0])) std::fprintf(stderr, "mean chroma error %.2f, reduced %.2f\n", mean[1], mean[0]);
    EXPECT_TRUE(mean[1] < 5.0); // the matrix makes the colours stronger, the false ones too
    EXPECT_TRUE(mean[1] < mean[0]);
}

// 1280x720 must not be noisier than what opd2515_isp::hd makes.
static void testNoiseStaysTheSame() {
    for (const Cam &c : kCams) {
        const Raw r = packRaw(c.w, c.h, c.black, [](uint32_t, uint32_t) {
            uint32_t sum = 0u; // six dice for a bell shape
            for (int k = 0; k < 6; ++k) sum += rnd() % 17u;
            return 250u + sum;
        });
        double deviation[2] = {};
        for (int hd = 0; hd < 2; ++hd) {
            Nv12 p(1280u, 720u);
            IspState st = neutralGains();
            EXPECT_TRUE(hd ? renderHd(r, 0u, c.mirror, st, &p) : renderOther(r, 0u, c.mirror, st, &p));
            double sum = 0.0, square = 0.0;
            for (uint32_t y = 0u; y < 720u; ++y) {
                for (uint32_t x = 0u; x < 1280u; ++x) { sum += p.Y(x, y); square += p.Y(x, y) * p.Y(x, y); }
            }
            const double mean = sum / (1280.0 * 720.0);
            deviation[hd] = std::sqrt(square / (1280.0 * 720.0) - mean * mean);
        }
        if (!(deviation[1] < 1.1 * deviation[0])) {
            std::fprintf(stderr, "from %ux%u: noise %.2f, other sizes %.2f\n", c.w, c.h, deviation[1], deviation[0]);
        }
        EXPECT_TRUE(deviation[1] < 1.1 * deviation[0]);
    }
}

// Nothing but noise around black, or a little above. Cut off at black before the pixels are averaged, only its upper half would
// remain and make a grey picture. 1280x720 must not be brighter than opd2515_isp::hd makes it, or than
// the scene without noise.
static void testDarkStaysDark() {
    for (const Cam &c : kCams) {
        for (const uint32_t above : { 0u, 10u }) {
            const Raw r = packRaw(c.w, c.h, c.black, [&](uint32_t, uint32_t) {
                uint32_t sum = 0u; // mean 48, deviation 12
                for (int k = 0; k < 6; ++k) sum += rnd() % 17u;
                return c.black + above + sum - 48u;
            });
            const double light[3] = { above * 1700.0 / 1024.0 / 1023.0, lightOf(above), above * 1900.0 / 1024.0 / 1023.0 };
            double mean[2] = {};
            for (int hd = 0; hd < 2; ++hd) {
                Nv12 p(1280u, 720u);
                IspState st = neutralGains();
                st.gainRQ10 = 1700u;
                st.gainBQ10 = 1900u;
                EXPECT_TRUE(hd ? renderHd(r, 0u, c.mirror, st, &p) : renderOther(r, 0u, c.mirror, st, &p));
                for (uint32_t y = 0u; y < 720u; ++y) for (uint32_t x = 0u; x < 1280u; ++x) mean[hd] += p.Y(x, y) / (1280.0 * 720.0);
            }
            const double most = std::max(mean[0], bt709(light).y) + 0.5;
            if (!(mean[1] < most)) std::fprintf(stderr, "from %ux%u: %u above black: %.1f, at most %.1f\n", c.w, c.h, above, mean[1], most);
            EXPECT_TRUE(mean[1] < most);
        }
    }
}

static void testSlices() {
    const Raw r = noiseAndEdges(kRearBinW, kRearBinH, 64u);
    for (const Size f : hdFormats(r.w, r.h)) {
        for (const uint32_t rot : kTurns) {
            Nv12 one(f.w, f.h);
            AwbAccum a = {};
            EXPECT_TRUE(renderHd(r, rot, false, neutralGains(), &one, 1u, &a));
            for (uint32_t n = 2u; n <= kHdSlices; ++n) {
                Nv12 many(f.w, f.h);
                AwbAccum b = {};
                EXPECT_TRUE(renderHd(r, rot, false, neutralGains(), &many, n, &b));
                EXPECT_TRUE(one.y == many.y && one.uv == many.uv);
                EXPECT_TRUE(a.sumR == b.sumR && a.sumG == b.sumG && a.sumB == b.sumB && a.samples == b.samples);
            }
            // They run at the same time: no byte may belong to two of them. Luma never is 0xee, the filling of the buffers.
            auto pipe = std::make_unique<HdPipeline>();
            EXPECT_TRUE(pipe->prepare(r.w, r.h, r.stride, r.black, rot, false, f.w, f.h));
            const HdFrame frame = pipe->frame(r.bytes.data(), neutralGains());
            std::vector<uint8_t> writers(one.y.size(), 0u);
            for (uint32_t s = 0u; s < kHdSlices; ++s) {
                Nv12 part(f.w, f.h);
                renderHdSlice(pipe->plan, frame, s, kHdSlices, &pipe->scratch[s], part.y.data(), part.stride,
                              part.uv.data(), part.stride, &a);
                for (size_t i = 0u; i < writers.size(); ++i) writers[i] = static_cast<uint8_t>(writers[i] + (part.y[i] != 0xeeu));
            }
            EXPECT_TRUE(*std::max_element(writers.begin(), writers.end()) == 1u);
        }
    }
}

// A frame without room behind the rows: nothing behind the last pixel may be read.
static void testTightRows() {
    auto value = [](uint32_t x, uint32_t y) { return 100u + (x * 7u + y * 13u) % 800u; };
    const Raw loose = packRaw(2104u, 1560u, 64u, value), tight = packRaw(2104u, 1560u, 64u, value, 2630u);
    for (const uint32_t rot : { 0u, 90u }) {
        Nv12 a(1280u, 720u), b(1280u, 720u);
        EXPECT_TRUE(renderHd(loose, rot, false, neutralGains(), &a));
        EXPECT_TRUE(renderHd(tight, rot, false, neutralGains(), &b));
        EXPECT_TRUE(a.y == b.y && a.uv == b.uv);
    }
}

// What cannot be made is refused, and the caller takes the other way.
static void testRefusals() {
    auto plan = std::make_unique<HdPlan>();
    EXPECT_TRUE(makeHdPlan(2104u, 1560u, 2640u, 64u, 0u, false, 1920u, 1080u, plan.get()));
    EXPECT_TRUE(!makeHdPlan(2104u, 1560u, 2640u, 64u, 0u, false, 640u, 480u, plan.get()));   // not made here
    EXPECT_TRUE(!makeHdPlan(2104u, 1560u, 2640u, 64u, 0u, false, 2104u, 1560u, plan.get()));
    EXPECT_TRUE(!makeHdPlan(2104u, 1560u, 2629u, 64u, 0u, false, 1920u, 1080u, plan.get())); // a row does not fit in the stride
    EXPECT_TRUE(!makeHdPlan(4160u, 3120u, 5200u, 64u, 0u, false, 1920u, 1080u, plan.get())); // no room for such rows
    EXPECT_TRUE(!makeHdPlan(1560u, 2104u, 1952u, 64u, 0u, false, 1280u, 720u, plan.get()));
    EXPECT_TRUE(!makeHdPlan(2102u, 1560u, 2640u, 64u, 0u, false, 1920u, 1080u, plan.get())); // half a RAW10 group
    EXPECT_TRUE(!makeHdPlan(2104u, 1559u, 2640u, 64u, 0u, false, 1920u, 1080u, plan.get()));
    EXPECT_TRUE(!makeHdPlan(2104u, 1560u, 2640u, 1023u, 0u, false, 1920u, 1080u, plan.get()));
    EXPECT_TRUE(!makeHdPlan(0u, 0u, 0u, 64u, 0u, false, 1920u, 1080u, plan.get()));          // the camera waits, the screen is off
    EXPECT_TRUE(!makeHdPlan(2104u, 1560u, 2640u, 64u, 0u, false, 1920u, 1080u, nullptr));
}

// A stream changes format and rotation while it runs; every frame must use the plan of its own geometry.
static void testPipelineFollowsChanges() {
    const Raw r = noiseAndEdges(kRearBinW, kRearBinH, 64u);
    auto pipe = std::make_unique<HdPipeline>();
    const struct { uint32_t rot, w, h; bool mirror; } steps[] = {
        { 0u, 1920u, 1080u, false }, { 90u, 1920u, 1080u, false }, { 90u, 1280u, 720u, false },
        { 180u, 1280u, 720u, false }, { 180u, 1280u, 720u, true }, { 0u, 1920u, 1080u, false } };
    for (const auto &st : steps) {
        Nv12 want(st.w, st.h);
        EXPECT_TRUE(renderHd(r, st.rot, st.mirror, neutralGains(), &want));
        for (int again = 0; again < 2; ++again) {
            Nv12 got(st.w, st.h);
            EXPECT_TRUE(render(*pipe, r, st.rot, st.mirror, neutralGains(), kHdSlices, &got));
            EXPECT_TRUE(got.y == want.y && got.uv == want.uv);
        }
    }
    for (int again = 0; again < 2; ++again) { // a refusal is not remembered as a success
        EXPECT_TRUE(!pipe->prepare(2104u, 1560u, 2640u, 64u, 0u, false, 640u, 480u));
    }
    EXPECT_TRUE(pipe->prepare(2104u, 1560u, 2640u, 64u, 0u, false, 1920u, 1080u));
}

int main() {
    testFormats();
    testFlatScenesLookTheSame();
    testUprightTakesBothGreens();
    testWhiteBalance();
    testAgainstFormula();
    testOrientationUnchanged();
    testExactOneToOne();
    testFullHdShowsFineLines();
    testHdKeepsFineSines();
    testFullHdIsSharp();
    testHardEdges();
    testFalseColour();
    testNoiseStaysTheSame();
    testDarkStaysDark();
    testSlices();
    testTightRows();
    testRefusals();
    testPipelineFollowsChanges();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_hd_host_test: %d FAILURES\n", gFail);
        return 1;
    }
    std::printf("camera_hd_host_test: ALL 18 SUITES PASSED (1920x1080 and 1280x720 from every photosite)\n");
    return 0;
}
