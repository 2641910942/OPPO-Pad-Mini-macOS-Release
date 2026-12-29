// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which display does opd-colorspace take for the tablet's own? The test brings the displays, the rule is opd-panel.h itself.
#include <cstdio>
#include <vector>

#include "Opd2515DisplayProto.h"
#include "../tools/tablet/opd-panel.h"

// The display driver publishes kPanelProductIdOpd2515 (encoded). The vendor number comes from macOS.
static_assert(uint32_t{kOpdPanelProduct} == opd2515_disp::kPanelProductIdOpd2515, "product of the panel");
static_assert(uint32_t{kOpdPanelVendor} == opd2515_disp::kPanelVendorIdApple, "vendor of built-in panels");

struct Display {
    CGDirectDisplayID id;
    bool builtin;
    uint32_t vendor, product;
};
static std::vector<Display> gOnline;
static CGError gListError = kCGErrorSuccess;

static Display find(CGDirectDisplayID id) {
    for (const auto &d : gOnline) if (d.id == id) return d;
    return {};
}
CGError CGGetOnlineDisplayList(uint32_t max, CGDirectDisplayID *ids, uint32_t *count) {
    *count = 0u;
    for (const auto &d : gOnline) if (*count < max) ids[(*count)++] = d.id;
    return gListError;
}
uint32_t CGDisplayVendorNumber(CGDirectDisplayID id) { return find(id).vendor; }
uint32_t CGDisplayModelNumber(CGDirectDisplayID id) { return find(id).product; }
uint32_t CGDisplayIsBuiltin(CGDirectDisplayID id) { return find(id).builtin ? 1u : 0u; }

static int gFails = 0;
static void expect(const char *what, const std::vector<Display> &online, CGDirectDisplayID want) {
    gOnline = online;
    const CGDirectDisplayID got = opdPanel();
    if (got == want) return;
    std::fprintf(stderr, "FAIL: %s: display %u, expected %u\n", what, got, want);
    ++gFails;
}

int main() {
    // As macOS reported them on the tablet. The copy: once the only display, most likely WindowServer's virtual copy of the panel.
    const Display panel   = {1u, true,  0x0610u, 0x2515u};
    const Display copy    = {4u, false, 0x0610u, 0x2515u};
    // Made up. The main display comes first in every list.
    const Display older   = {1u, true,  0x0610u, opd2515_disp::kPanelProductIdUnknown};
    const Display monitor = {2u, false, 0x10acu, 0xa0c7u};
    const Display flagged = {2u, true,  0x10acu, 0xa0c7u};
    const Display apple   = {3u, false, 0x0610u, 0xae3fu};

    expect("the tablet alone", {panel}, 1u);
    expect("the monitor is the main display", {monitor, panel}, 1u);
    expect("a monitor of Apple's is the main display", {apple, panel}, 1u);
    expect("the monitor is called built in", {flagged, panel}, 1u);
    expect("no readable product number", {monitor, older}, 1u);
    expect("only the copy", {copy}, 4u);
    expect("the copy and the panel", {copy, panel}, 1u);
    expect("the monitor and the copy", {monitor, copy}, 4u);
    expect("only the monitor", {monitor}, 0u);
    expect("no display", {}, 0u);
    gListError = 1000;
    expect("the list cannot be read", {panel}, 0u);

    if (gFails) return 1;
    std::puts("own_panel_host_test: ALL PASSED");
    return 0;
}
