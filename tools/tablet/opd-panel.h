// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-panel.h: which of the displays is the tablet's own? The main display may be an external monitor.
#pragma once

#include <CoreGraphics/CoreGraphics.h>

// What macOS reports for the panel: its own vendor number for built-in panels, and the product number of our display driver
// (kPanelVendorIdApple, kPanelProductIdOpd2515 in Opd2515DisplayProto.h).
enum { kOpdPanelVendor = 0x0610, kOpdPanelProduct = 0x2515 };

// Built in and the panel's numbers, else the numbers alone, else built in alone. The numbers alone: while no hardware screen
// can be used WindowServer most likely shows a virtual copy of the panel, with its numbers but not built in. Built in alone: a driver
// whose product number macOS cannot read.
// kCGNullDirectDisplay: none of the displays is the panel.
static inline CGDirectDisplayID opdPanel(void) {
    CGDirectDisplayID ids[16] = {0}, panel = kCGNullDirectDisplay;
    uint32_t count = 0;
    int best = 0;
    if (CGGetOnlineDisplayList(16, ids, &count) != kCGErrorSuccess) return kCGNullDirectDisplay;
    for (uint32_t i = 0; i < count; i++) {
        int signs = CGDisplayIsBuiltin(ids[i]) ? 1 : 0;
        if (CGDisplayVendorNumber(ids[i]) == kOpdPanelVendor && CGDisplayModelNumber(ids[i]) == kOpdPanelProduct) signs += 2;
        if (signs > best) {
            best = signs;
            panel = ids[i];
        }
    }
    return panel;
}
