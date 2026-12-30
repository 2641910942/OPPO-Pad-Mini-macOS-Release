// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac host ASan+UBSan unit test for OPDCameraFormatList.h — the format-order and
// classification contract shared verbatim with OPDCameraExtension.mm.
//
// Fail-before-Fix: the pre-fix extension advertised [1280x720, 640x480, native]
// (index 0 = 720p), so Photo Booth's default pick was the ISP nearest-neighbour
// upscale and the preview looked soft. The vectors below lock the post-fix order
// (native 1:1 FIRST), verified on the tablet 2026-12-28: index 0 == sensor-native
// => sharp preview; 720p/480p remain available by format description.
#include "../tools/tablet/OPDCamera/OPDCameraFormatList.h"

#include <cstdio>
#include <cstring>

using namespace opdcamera;

static int gFail = 0;

#define EXPECT_EQ(a, b) do { \
    auto _a = (a); auto _b = (b); \
    if (_a != _b) { \
        std::fprintf(stderr, "FAIL %s:%d: %s (%llu) != %s (%llu)\n", \
            __FILE__, __LINE__, #a, (unsigned long long)_a, #b, (unsigned long long)_b); \
        ++gFail; \
    } \
} while (0)

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); \
        ++gFail; \
    } \
} while (0)

static void testFormatOrderFrontNativeFirst() {
    // Front SC820CS bin 1632x1224 -> 816x612 output (tablet-verified 2026-12-28).
    uint32_t out[3][2] = {};
    const uint32_t n = opdCameraFormatOrder(816u, 612u, out);
    EXPECT_EQ(n, 3u);
    EXPECT_EQ(out[0][0], 816u);   // index 0 = native 1:1 (sharp default for PB)
    EXPECT_EQ(out[0][1], 612u);
    EXPECT_EQ(out[1][0], 1280u);
    EXPECT_EQ(out[1][1], 720u);
    EXPECT_EQ(out[2][0], 640u);
    EXPECT_EQ(out[2][1], 480u);
}

static void testFormatOrderRearNativeFirst() {
    // Rear SC1320CS bin 2104x1560 -> 1052x780 output (tablet-verified 2026-12-28).
    uint32_t out[3][2] = {};
    const uint32_t n = opdCameraFormatOrder(1052u, 780u, out);
    EXPECT_EQ(n, 3u);
    EXPECT_EQ(out[0][0], 1052u);
    EXPECT_EQ(out[0][1], 780u);
    EXPECT_EQ(out[1][0], 1280u);
    EXPECT_EQ(out[1][1], 720u);
    EXPECT_EQ(out[2][0], 640u);
    EXPECT_EQ(out[2][1], 480u);
}

static void testFormatOrderDeduplicatesStandards() {
    // Native == 720p: no duplicate entry, 720p stays index 0.
    uint32_t out[3][2] = {};
    uint32_t n = opdCameraFormatOrder(1280u, 720u, out);
    EXPECT_EQ(n, 2u);
    EXPECT_EQ(out[0][0], 1280u);
    EXPECT_EQ(out[0][1], 720u);
    EXPECT_EQ(out[1][0], 640u);
    EXPECT_EQ(out[1][1], 480u);

    // Native == 480p: 720p first, 480p second.
    n = opdCameraFormatOrder(640u, 480u, out);
    EXPECT_EQ(n, 2u);
    EXPECT_EQ(out[0][0], 1280u);
    EXPECT_EQ(out[0][1], 720u);
    EXPECT_EQ(out[1][0], 640u);
    EXPECT_EQ(out[1][1], 480u);
}

static void testFormatOrderSwappedAspectNative() {
    // Portrait-swapped native (9:16, e.g. 720x1280): matches neither standard, so it
    // still takes index 0 and both standards follow (3-entry path).
    uint32_t out[3][2] = {};
    const uint32_t n = opdCameraFormatOrder(720u, 1280u, out);
    EXPECT_EQ(n, 3u);
    EXPECT_EQ(out[0][0], 720u);
    EXPECT_EQ(out[0][1], 1280u);
    EXPECT_EQ(out[1][0], 1280u);
    EXPECT_EQ(out[1][1], 720u);
    EXPECT_EQ(out[2][0], 640u);
    EXPECT_EQ(out[2][1], 480u);
}

static void testClassificationConstants() {
    // AVCapture rule: maker must start with "Apple" for a 'bltn' device to be
    // classified BuiltInWideAngleCamera (cf. yzddmr6/onepluspad-2pro-macos#828).
    EXPECT_TRUE(std::strncmp(kOpdCameraProviderManufacturer, "Apple", 5) == 0);
    // FourCC values must equal IOAudioTypes.h kIOAudioDeviceTransportTypeBuiltIn/Other.
    EXPECT_EQ(kOpdCameraTransportBuiltIn, 0x626C746Eu);  // 'bltn'
    EXPECT_EQ(kOpdCameraTransportOther, 0x6F746872u);    // 'othr'
}

static void testHdFormatOrder() {
    uint32_t rear[5][2] = {};
    const uint32_t nRear = opdCameraHdFormatOrder(4160u, 3120u, 2104u, 1560u, true, rear);
    EXPECT_EQ(nRear, 5u);
    EXPECT_EQ(rear[0][0], 4160u); EXPECT_EQ(rear[0][1], 3120u);
    EXPECT_EQ(rear[1][0], 2104u); EXPECT_EQ(rear[1][1], 1560u);
    EXPECT_EQ(rear[2][0], 1920u); EXPECT_EQ(rear[2][1], 1080u);
    EXPECT_EQ(rear[3][0], 1280u); EXPECT_EQ(rear[3][1], 720u);
    EXPECT_EQ(rear[4][0], 640u);  EXPECT_EQ(rear[4][1], 480u);

    uint32_t front[5][2] = {};
    const uint32_t nFront = opdCameraHdFormatOrder(3264u, 2448u, 1632u, 1224u, false, front);
    EXPECT_EQ(nFront, 4u);
    EXPECT_EQ(front[0][0], 3264u); EXPECT_EQ(front[0][1], 2448u);
    EXPECT_EQ(front[1][0], 1632u); EXPECT_EQ(front[1][1], 1224u);
    EXPECT_EQ(front[2][0], 1280u); EXPECT_EQ(front[2][1], 720u);
    EXPECT_EQ(front[3][0], 640u);  EXPECT_EQ(front[3][1], 480u);
}

int main() {
    testFormatOrderFrontNativeFirst();
    testFormatOrderRearNativeFirst();
    testFormatOrderDeduplicatesStandards();
    testFormatOrderSwappedAspectNative();
    testClassificationConstants();
    testHdFormatOrder();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_format_list_host_test: %d assertion(s) failed\n", gFail);
        return 1;
    }
    std::printf("camera_format_list_host_test: PASS\n");
    return 0;
}
