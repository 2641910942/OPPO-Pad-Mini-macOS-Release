// SPDX-License-Identifier: BSD-2-Clause-Patent
// Interference that whole lines of the touch panel pick up, on this panel mostly with a cable in the USB socket.
//
// A line runs from column 0 to column 47. The interference is strong along its first half and fades towards its end, always with the same shape, only
// another height (99.2 % of the energy of 38 noisy frames recorded on 2026-12-25; the rest is the converter's noise of 2 counts). Taking the median
// of a line away leaves what the shape bends: up to 161 counts at the far end, with 120 for a finger. So here the shape goes too.
//
// A forearm along the lines can look like that shape, and taking it away would turn the free end of its lines into a touch. Two things tell them apart:
// - The panel has the interference in blocks of 16 lines, all or none, and it lifts some lines of a block while it lowers others (each of the 52 noisy
//   blocks of the recording). A touch only lowers. And the direction changes at least twice from the first line to the last: a hand, and an area that
//   reads the wrong way round because the baseline was taken with something on the glass, lie in one piece each and change it once. Where a block does
//   not show all that, nothing here is used and the median is taken, as without this file.
// - It fades towards the end of the line and does not come out on the other side of nothing. A fit that does is a touch.
// And a panel whose interference has another shape keeps the median: this one has to show itself first, on lines that follow it nearly from end to end.
//
// No kernel dependency (tests/touch_line_host_test.cpp).
#pragma once
#include <stdint.h>

namespace opd2515_touch {

constexpr uint32_t kLineCells = 48u;
// The shape, 1024 = its root mean square; a polynomial through the first principal component of those frames.
constexpr int32_t kLineShape[kLineCells] = {
    1055, 1128, 1179, 1212, 1234, 1246, 1253, 1256, 1257, 1256, 1254, 1251, 1248, 1245, 1240, 1235, 1228, 1220, 1210, 1198, 1185, 1170, 1152, 1133,
    1112, 1090, 1067, 1042, 1016, 990,  962,  934,  905,  875,  845,  812,  779,  743,  704,  663,  619,  571,  519,  464,  404,  342,  278,  213};
constexpr int32_t kLineBend = 1257 - 213;       // between its highest and its last cell
constexpr uint32_t kLineBlock = 16u;            // lines that have the interference together
constexpr uint32_t kLineParts = 8u, kLinePart = kLineCells / kLineParts;
constexpr uint32_t kLineHalf = kLineCells / 2u, kLineFirst = 3u;    // the shape is too much the same at cells 0 to 2 and 24 to 26
constexpr int32_t  kLineFlat  = 16;     // a line with no more than this between its cells: no touch, no shape, its mean is enough
constexpr int32_t  kLineQuiet = 12;     // so far from the fit at most is a cell that nobody touches; the noise bends the recorded lines by 10
constexpr int32_t  kLineGood  = 340;    // points of 576: no other fit needs a try
constexpr int32_t  kLineSeen  = 24;     // a line this high shows interference: in the recording quiet blocks go both ways by 21 at most, noisy ones by 27 at least
constexpr int64_t  kLineProof = 40;     // cells on the fit in a line that proves the shape: all 48 in each of the 607 recorded lines, less a finger or two
constexpr uint32_t kLineKnown = 1200;   // frames, 10 s of scanning: so long it stays proved, for a hand that covers all lines of a block
constexpr int64_t  kLineFew   = 20;     // a fit on fewer cells may be a touch or a wrong baseline: its offset must be one that interference has
constexpr int32_t  kLineTurn  = 48;     // so far a fit may come out on the other side of nothing (38 in the recording), and so large may an offset be (41)
constexpr int32_t  kLineEven  = 20;     // the same for a line that is to show that there is interference

struct LineFit { int64_t height; int32_t offset; };   // height with 16 bits behind the point, where the shape is 1024

inline int32_t linePart(int64_t height, int32_t shape) { return static_cast<int32_t>((height * shape + (1 << 25)) >> 26); }
inline int32_t lineOff(const int32_t *d, const LineFit &f, uint32_t c) { return d[c] - f.offset - linePart(f.height, kLineShape[c]); }

inline int32_t hbpMedianInPlace(int32_t *buf, uint32_t n) {
    if (n == 0u) return 0;
    for (uint32_t i = 1u; i < n; ++i) {
        int32_t key = buf[i];
        uint32_t j = i;
        while (j > 0u && buf[j - 1u] > key) {
            buf[j] = buf[j - 1u];
            --j;
        }
        buf[j] = key;
    }
    return buf[n / 2u];
}

// The cells that a fit explains: those that nobody touches, if it is right. `points`: how well, the nearer a cell the more. A touch only lowers, so
// cells that lie above the fit speak against it.
struct LineCells { int64_t n, s, ss, v, sv; int32_t points; };
inline bool lineCells(const int32_t *d, const LineFit &f, LineCells &q) {
    q = LineCells{0, 0, 0, 0, 0, 0};
    for (uint32_t c = 0u; c < kLineCells; ++c) {
        const int64_t shape = kLineShape[c];
        const int32_t off = lineOff(d, f, c);
        if (off > kLineQuiet) q.points -= kLineQuiet;
        if (off > kLineQuiet || off < -kLineQuiet) continue;
        ++q.n; q.s += shape; q.ss += shape * shape; q.v += d[c]; q.sv += d[c] * shape;
        q.points += kLineQuiet - (off < 0 ? -off : off);
    }
    if (q.n >= kLineCells / 3u && q.n * q.ss - q.s * q.s >= q.n * q.n * 32 * 32) return true;
    q.points = 0;                       // less than a third of the line, or all of about the same height of the shape: they tell no slope
    return false;
}

// The difference between the lowest and the highest cell; `out`: no height, the mean.
inline int64_t flatLine(const int32_t *d, LineFit &out) {
    int32_t least = d[0], most = d[0];
    int64_t sum = 0;
    for (uint32_t c = 0u; c < kLineCells; ++c) {
        if (d[c] < least) least = d[c];
        if (d[c] > most) most = d[c];
        sum += d[c];
    }
    out.height = 0;
    out.offset = static_cast<int32_t>((sum + (sum >= 0 ? 24 : -24)) / 48);
    return static_cast<int64_t>(most) - least;
}

// Whether a fit ends on the other side of nothing by more than `most`. One that hardly bends is an offset, and those have any size.
inline bool lineTurns(const LineFit &f, int32_t most) {
    const int32_t bend = linePart(f.height, kLineBend), end = f.offset + linePart(f.height, kLineShape[kLineCells - 1u]);
    return bend < 0 ? -bend > most && end > most : bend > most && -end > most;
}

// `scratch`: kLineCells numbers. False: no fit is good, nothing is known about the line.
inline bool fitLine(const int32_t *d, int32_t *scratch, LineFit &out) {
    if (flatLine(d, out) <= kLineFlat) return true;
    // Two places of the line tell a height. The fit that explains the line best wins, and the cells that it explains make it exact.
    LineCells best = {0, 0, 0, 0, 0, 0};
    const auto attempt = [&](int32_t a, int32_t shapeA, int32_t b, int32_t shapeB) {
        if (best.points >= kLineGood || shapeA == shapeB) return;
        LineFit f = {(static_cast<int64_t>(a) - b) * (1 << 26) / (shapeA - shapeB), 0};
        f.offset = (a - linePart(f.height, shapeA) + b - linePart(f.height, shapeB)) / 2;
        LineCells q;
        if (lineCells(d, f, q) && q.points > best.points) best = q;
    };
    // Two cells half a line apart, the most telling pair first. Fingers leave gaps of a few cells: a pair without any finger has it right.
    for (uint32_t c = kLineHalf; c-- > kLineFirst;) attempt(d[c], kLineShape[c], d[c + kLineHalf], kLineShape[c + kLineHalf]);
    if (best.points < kLineGood) {
        // A long touch has one cell of every pair. Then two parts of the line that it left free: every two of eight, each part its median.
        int32_t part[kLineParts], shape[kLineParts];
        const auto middle = [&](const int32_t *from) {
            for (uint32_t c = 0u; c < kLinePart; ++c) scratch[c] = from[c];
            const int32_t upper = hbpMedianInPlace(scratch, kLinePart);
            return (upper + scratch[kLinePart / 2u - 1u]) / 2;
        };
        for (uint32_t i = 0u; i < kLineParts; ++i) { part[i] = middle(d + i * kLinePart); shape[i] = middle(kLineShape + i * kLinePart); }
        for (uint32_t i = 0u; i + 1u < kLineParts; ++i)
            for (uint32_t k = i + 1u; k < kLineParts; ++k) attempt(part[i], shape[i], part[k], shape[k]);
    }
    if (best.points <= 0) return false;
    // Least squares.
    const int64_t slope = (best.n * best.sv - best.s * best.v) * 65536 / (best.n * best.ss - best.s * best.s);   // counts for one step of the shape, 16 bits
    out.height = slope * 1024;
    out.offset = static_cast<int32_t>(((best.v * 65536 - slope * best.s) / best.n + (1 << 15)) >> 16);
    if (best.n < kLineFew && (out.offset > kLineTurn || out.offset < -kLineTurn)) return false;
    return !lineTurns(out, kLineTurn);
}

// What a block of lines shows: no interference, lines that go both ways by turns, or the same on lines that prove the shape.
enum class BlockShows : uint8_t { kNothing, kBothWays, kShape };

// `fit`: what to take from each of `lines` lines. A line without a good fit gives its median.
inline BlockShows fitBlock(const int32_t *d, uint32_t lines, int32_t *scratch, LineFit *fit) {
    bool fullUp = false, fullDown = false;
    int32_t way = 0, changes = 0;       // direction of the last line that shows interference: 1 up, -1 down
    for (uint32_t r = 0u; r < lines; ++r, d += kLineCells) {
        LineFit &f = fit[r];
        if (!fitLine(d, scratch, f)) {
            for (uint32_t c = 0u; c < kLineCells; ++c) scratch[c] = d[c];
            f = LineFit{0, hbpMedianInPlace(scratch, kLineCells)};
        }
        const bool isUp = f.height > kLineSeen * 65536, isDown = f.height < -kLineSeen * 65536;
        LineCells q;
        if ((!isUp && !isDown) || lineTurns(f, kLineEven) || !lineCells(d, f, q)) continue;
        if (way == (isUp ? -1 : 1)) ++changes;
        way = isUp ? 1 : -1;
        if (q.n >= kLineProof) (isUp ? fullUp : fullDown) = true;
    }
    if (changes < 2) return BlockShows::kNothing;
    return fullUp && fullDown ? BlockShows::kShape : BlockShows::kBothWays;
}

// Whether to take the fits of a block. `known`: frames that the shape stays proved, one less with each frame.
inline bool takeBlock(BlockShows shows, uint32_t &known) {
    if (shows == BlockShows::kShape) known = kLineKnown;
    return known > 0u && shows != BlockShows::kNothing;
}

inline void takeLine(int32_t *d, const LineFit &f) {
    for (uint32_t c = 0u; c < kLineCells; ++c) d[c] = lineOff(d, f, c);
}

} // namespace opd2515_touch
