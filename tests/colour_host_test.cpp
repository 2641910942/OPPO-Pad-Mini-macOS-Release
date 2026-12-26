// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the panel's colour temperature (board/opd2515/package/Opd2515Colour.h).
#include "Opd2515Colour.h"
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace opd2515_colour;

// Colour of a black body, from another source than the table under test: Kim et al., "Design of advanced color temperature control system for
// HDTV applications" (2002), the cubic fit of the Planckian locus; then CIE XYZ -> linear Display P3 (D65), brightest channel = 1.
struct Light { double r, g, b; };
static Light blackBody(double k) {
    const double a = 1e9 / (k * k * k), b = 1e6 / (k * k), c = 1e3 / k;
    const double x = k <= 4000.0 ? -0.2661239 * a - 0.2343589 * b + 0.8776956 * c + 0.179910 : -3.0258469 * a + 2.1070379 * b + 0.2226347 * c + 0.240390;
    const double y = k <= 2222.0 ? -1.1063814 * x * x * x - 1.34811020 * x * x + 2.18555832 * x - 0.20219683
                   : k <= 4000.0 ? -0.9549476 * x * x * x - 1.37418593 * x * x + 2.09137015 * x - 0.16748867
                                 :  3.0817580 * x * x * x - 5.87338670 * x * x + 3.75112997 * x - 0.37001483;
    const double X = x / y, Z = (1.0 - x - y) / y;
    Light l = { 2.4934969 * X - 0.9313836 - 0.4027108 * Z, -0.8294890 * X + 1.7626641 + 0.0236247 * Z, 0.0358458 * X - 0.0761724 + 0.9568845 * Z };
    const double top = fmax(l.r, fmax(l.g, l.b));
    return { l.r / top, l.g / top, l.b / top };
}

int main() {
    assert(neutral(fromKelvin(0u)) && neutral(fromKelvin(kNeutralK)) && neutral(fromKelvin(9000u)));
    assert(same(fromKelvin(1000u), fromKelvin(kWarmestK)));

    Gains before = fromKelvin(kWarmestK);
    for (uint32_t k = kWarmestK + 1u; k <= 7000u; ++k) {
        const Gains g = fromKelvin(k);
        assert(g.r == kOne && g.g >= before.g && g.b >= before.b && g.b <= g.g && g.g <= kOne);
        assert(g.b - before.b < kOne / 160u);   // no visible step from one kelvin to the next
        before = g;
    }

    // The gains work on coded values (gamma 2.2). Relative to the neutral white they have to follow the black body's colour.
    const Light w = blackBody(kNeutralK);
    double worst = 0.0;
    for (uint32_t k = 2700u; k <= 6900u; k += 100u) {
        const Light l = blackBody(k);
        const double r = l.r / w.r, g = pow(l.g / w.g / r, 1.0 / 2.2), b = pow(fmax(l.b, 0.0) / w.b / r, 1.0 / 2.2);
        const Gains t = fromKelvin(k);
        const double dg = fabs(t.g / 32768.0 - g), db = fabs(t.b / 32768.0 - b);
        worst = fmax(worst, fmax(dg, db));
        if (k % 600u == 0u) printf("%u K: green %.3f (black body %.3f), blue %.3f (%.3f)\n", k, t.g / 32768.0, g, t.b / 32768.0, b);
    }
    printf("largest difference %.3f\n", worst);
    assert(worst < 0.05);
    puts("colour_host_test: ok");
}
