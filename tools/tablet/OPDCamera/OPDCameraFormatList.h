// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 camera stream-format & device-classification contract.
//
// Included verbatim by BOTH production (tools/tablet/OPDCamera/OPDCameraExtension.mm)
// and the Gate C host unit test (tests/camera_format_list_host_test.cpp), so the
// advertised format order and the AVFoundation classification constants can never
// drift between the extension and its test (AGENTS.md §4 same-source rule).
#pragma once

#include <cstdint>

namespace opdcamera {

// Advertised CMIOExtension stream formats, in advertisement order.
//
// Native 1:1 sensor quad FIRST: Photo Booth (and any app taking format index 0 as its
// default) gets the sensor's true resolution, sharp instead of the ISP's
// nearest-neighbour upscale. The standard 1280x720 (QuickTime High MG1280x720Video &
// WebRTC 720p, ZERO VTPixelTransferSession Metal blit) and 640x480 (MG640x480Video)
// stay available for apps that ask for them by format description.
//
// Exception: when the native size is exactly 640x480 the native entry is
// deduplicated away, so 720p takes index 0 (pinned by the host test). No live
// hardware hits this — the OPD2515 sensors are 816x612 / 1052x780.
//
// out[3][2] receives {width, height} per format; the return value is the number of
// formats written (2 when the native size already equals one of the two standards).
inline uint32_t opdCameraFormatOrder(uint32_t nativeW, uint32_t nativeH, uint32_t out[3][2]) {
    uint32_t n = 0u;
    if ((nativeW != 1280u || nativeH != 720u) && (nativeW != 640u || nativeH != 480u)) {
        out[n][0] = nativeW;
        out[n][1] = nativeH;
        ++n;
    }
    out[n][0] = 1280u;
    out[n][1] = 720u;
    ++n;
    out[n][0] = 640u;
    out[n][1] = 480u;
    ++n;
    return n;
}

// -[AVCaptureDALDevice deviceType] is BuiltInWideAngleCamera only for a 'bltn' device
// whose maker starts with "Apple" (cf. yzddmr6/onepluspad-2pro-macos#828).
inline constexpr const char *kOpdCameraProviderManufacturer = "Apple Inc.";

// IOAudioTypes.h transport FourCCs spelled out as explicit hex so this header stays
// dependency-free: kIOAudioDeviceTransportTypeBuiltIn = 'bltn',
// kIOAudioDeviceTransportTypeOther = 'othr'.
inline constexpr uint32_t kOpdCameraTransportBuiltIn = 0x626C746Eu;  // 'bltn'
inline constexpr uint32_t kOpdCameraTransportOther = 0x6F746872u;    // 'othr'

}  // namespace opdcamera
