// SPDX-License-Identifier: BSD-2-Clause-Patent
// Colour temperature of the built-in panel as gains for the display processor's colour matrix (PCC).
// No kernel dependency: tests/colour_host_test.cpp builds this file.
#pragma once
#include <stdint.h>

namespace opd2515_colour {

constexpr uint32_t kOne = 0x8000u;   // 1.0 in the block's registers (15 fraction bits)
constexpr uint32_t kNeutralK = 6940u, kWarmestK = 2610u;

struct Gains { uint32_t r, g, b; };
inline bool same(const Gains &a, const Gains &b) { return a.r == b.r && a.g == b.g && a.b == b.b; }
inline bool neutral(const Gains &a) { return a.r == kOne && a.g == kOne && a.b == kOne; }

// The gains ColorOS uses on this panel; straight lines between the points. 0 and everything from kNeutralK up = no change.
inline Gains fromKelvin(uint32_t k) {
    static constexpr struct { uint16_t k, r, g, b; } t[] = {
        {2610, 0x8000, 0x5f5c, 0x3333}, {3275, 0x8000, 0x699a, 0x45c3}, {3601, 0x8000, 0x6d71, 0x4d71}, {4290, 0x8000, 0x73d7, 0x5c29},
        {5028, 0x8000, 0x78f6, 0x68f6}, {5864, 0x8000, 0x7ccd, 0x73f8}, {6423, 0x8000, 0x7ed9, 0x7a5e}, {6940, 0x8000, 0x8000, 0x8000} };
    constexpr uint32_t n = sizeof(t) / sizeof(t[0]);
    if (k == 0u || k >= t[n - 1u].k) return { kOne, kOne, kOne };
    if (k <= t[0].k) return { t[0].r, t[0].g, t[0].b };
    uint32_t i = 1u;
    while (k > t[i].k) ++i;
    const uint32_t d = t[i].k - t[i - 1u].k, x = k - t[i - 1u].k;
    auto mix = [d, x](uint32_t a, uint32_t b) { return a + ((b - a) * x + d / 2u) / d; };   // the table only rises
    return { mix(t[i - 1u].r, t[i].r), mix(t[i - 1u].g, t[i].g), mix(t[i - 1u].b, t[i].b) };
}

}  // namespace opd2515_colour
