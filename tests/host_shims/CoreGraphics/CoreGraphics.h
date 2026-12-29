/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests: what of CoreGraphics tools/tablet/opd-panel.h uses. The test brings the displays. */
#ifndef OPD_HOST_COREGRAPHICS_H
#define OPD_HOST_COREGRAPHICS_H
#include <stdint.h>
typedef uint32_t CGDirectDisplayID;
typedef int32_t CGError;
#define kCGErrorSuccess 0
#define kCGNullDirectDisplay ((CGDirectDisplayID)0)
CGError CGGetOnlineDisplayList(uint32_t maxDisplays, CGDirectDisplayID *onlineDisplays, uint32_t *displayCount);
uint32_t CGDisplayVendorNumber(CGDirectDisplayID display);
uint32_t CGDisplayModelNumber(CGDirectDisplayID display);
uint32_t CGDisplayIsBuiltin(CGDirectDisplayID display);
#endif
