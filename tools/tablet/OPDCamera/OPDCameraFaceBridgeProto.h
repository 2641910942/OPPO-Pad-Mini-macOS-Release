// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Zero-dependency protocol & mutual access policy for OPDCamera's
// lockscreen-only front-camera frame bridge (Route B: zero kernel changes).
//
// Mutual authentication contract:
//   - Server (OPDCamera.systemextension) authenticates client via LOCAL_PEERTOKEN:
//     euid == 0 AND path in {kAllowedUnlockDaemon, kAllowedFaceWorker}.
//   - Client (opd-face-worker) authenticates server via LOCAL_PEERTOKEN BEFORE sending request:
//     server path MUST match /Users/<user>/Library/OPDCamera/OPDCamera.systemextension/Contents/MacOS/OPDCamera
//     (preventing any local process from spoofing the bridge socket to replay photos/video).
//   - Socket lives inside the user's ~/Library/OPDCamera/ directory (not world-writable /tmp)
//     with mode 0600, preventing other local users from unlinking or DoS-ing it.

#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace opd_cam_face_bridge {

constexpr const char *kBridgeRelSubpath = "/Library/OPDCamera/face-bridge.sock";
constexpr const char *kCameraExtRelPath = "/Library/OPDCamera/OPDCamera.systemextension/Contents/MacOS/OPDCamera";

constexpr uint32_t kReqMagic       = 0x46425251u; // "FBRQ"
constexpr uint32_t kFrameMagic     = 0x46424652u; // "FBFR"
constexpr uint32_t kProtoVersion   = 1u;

// Hard upper bounds to prevent runaway camera power draw even if a client misbehaves.
constexpr uint32_t kMaxSessionMs   = 4500u;
constexpr uint32_t kMaxFrames      = 60u;
constexpr uint32_t kMinDetEdge     = 160u;
constexpr uint32_t kMaxDetEdge     = 480u;
constexpr uint32_t kDefaultDetEdge = 320u;

enum BridgeStatus : uint32_t {
    kStatusOk            = 0u,
    kStatusUnauthorized  = 1u,
    kStatusNotLocked     = 2u,
    kStatusCameraBusy    = 3u,
    kStatusHardwareError = 4u,
    kStatusDone          = 5u,
    kStatusScreenOff     = 6u,
};

constexpr uint32_t kFlagHasDisplayRot = 1u << 0;
constexpr uint32_t kFlagRotShift      = 8u;
constexpr uint32_t kFlagRotMask       = 3u;

inline uint32_t encodeDisplayRotFlags(bool hasRot, uint32_t displayRotDeg) {
    if (!hasRot) return 0u;
    const uint32_t q = ((displayRotDeg / 90u) % 4u) & kFlagRotMask;
    return kFlagHasDisplayRot | (q << kFlagRotShift);
}

inline uint32_t resolveEffectiveDisplayRot(uint32_t reqFlags, uint32_t kernelRotDeg) {
    if ((reqFlags & kFlagHasDisplayRot) != 0u) {
        return ((reqFlags >> kFlagRotShift) & kFlagRotMask) * 90u;
    }
    return ((kernelRotDeg / 90u) % 4u) * 90u;
}

struct BridgeRequest {
    uint32_t magic;       // kReqMagic
    uint32_t version;     // kProtoVersion
    uint32_t maxFrames;   // clamped to [1, kMaxFrames]
    uint32_t timeoutMs;   // clamped to [200, kMaxSessionMs]
    uint32_t detEdge;     // long edge of upright BGR frame, clamped [160, 480]
    uint32_t flags;       // kFlagHasDisplayRot | ((rotDeg/90)<<8)
};

struct BridgeFrameHeader {
    uint32_t magic;         // kFrameMagic
    uint32_t status;        // BridgeStatus (kStatusOk => payloadBytes BGR888 follows)
    uint32_t width;         // upright width (even)
    uint32_t height;        // upright height (even)
    uint32_t payloadBytes;  // width * height * 3 when status == kStatusOk, else 0
    uint32_t greenMean8;    // fast RAW10 green luma mean for AE/low-light detection
    uint32_t displayRotDeg; // current display CW rotation
    uint32_t reserved;
    uint64_t seq;           // monotonic kernel camera frame sequence
};

static_assert(sizeof(BridgeRequest) == 24u, "BridgeRequest wire size");
static_assert(sizeof(BridgeFrameHeader) == 40u, "BridgeFrameHeader wire size");

constexpr const char *kAllowedUnlockDaemon = "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd";
constexpr const char *kAllowedFaceWorker   = "/Library/Application Support/org.unixnu.OPDFace/opd-face-worker";

// Validate username token (no path traversal, no slashes, non-empty).
inline bool isSafeUnixUsername(const std::string &user) {
    if (user.empty() || user.size() > 64u) return false;
    if (user == "." || user == "..") return false;
    for (char c : user) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

inline std::string bridgeSockPathForUser(const std::string &username) {
    if (!isSafeUnixUsername(username)) return "";
    return "/Users/" + username + kBridgeRelSubpath;
}

inline std::string expectedCameraExtPathForUser(const std::string &username) {
    if (!isSafeUnixUsername(username)) return "";
    return "/Users/" + username + kCameraExtRelPath;
}

// Server-side check: only root opd-unlockd or opd-face-worker (verified via LOCAL_PEERTOKEN)
// may connect to the lockscreen front-camera frame bridge.
inline bool peerMayUseFaceBridge(uint32_t euid, const std::string &auditProgramPath) {
    if (euid != 0u) return false;
    return auditProgramPath == kAllowedUnlockDaemon || auditProgramPath == kAllowedFaceWorker;
}

// Client-side mutual check: opd-face-worker MUST verify via LOCAL_PEERTOKEN that the listening
// server is the exact OPDCamera.systemextension binary owned by the expected user (UID >= 500)
// before trusting any video frames from the socket.
inline bool peerIsTrustedCameraExtension(uint32_t serverEuid,
                                         uint32_t expectedUserUid,
                                         const std::string &serverAuditPath,
                                         const std::string &expectedUsername) {
    if (expectedUserUid < 500u || serverEuid != expectedUserUid) return false;
    const std::string expectPath = expectedCameraExtPathForUser(expectedUsername);
    if (expectPath.empty()) return false;
    return serverAuditPath == expectPath;
}

// Validate & clamp client request parameters so a peer can never force unbounded streaming.
inline BridgeRequest sanitizeBridgeRequest(const BridgeRequest &in) {
    BridgeRequest out = in;
    if (out.maxFrames < 1u) out.maxFrames = 1u;
    if (out.maxFrames > kMaxFrames) out.maxFrames = kMaxFrames;
    if (out.timeoutMs < 200u) out.timeoutMs = 200u;
    if (out.timeoutMs > kMaxSessionMs) out.timeoutMs = kMaxSessionMs;
    if (out.detEdge < kMinDetEdge) out.detEdge = kMinDetEdge;
    if (out.detEdge > kMaxDetEdge) out.detEdge = kMaxDetEdge;
    return out;
}

inline void computeBridgeDims(uint32_t rotCwDeg, uint32_t detEdge, uint32_t &outW, uint32_t &outH) {
    const uint32_t rot = (rotCwDeg / 90u) * 90u % 360u;
    const uint32_t longSide = ((detEdge < kMinDetEdge ? kMinDetEdge : (detEdge > kMaxDetEdge ? kMaxDetEdge : detEdge)) + 1u) & ~1u;
    // Front SC820CS binned aspect ratio is 4:3 (1632x1224 -> 816x612)
    const uint32_t shortSide = ((longSide * 3u / 4u) + 1u) & ~1u;
    if (rot == 90u || rot == 270u) {
        outW = shortSide;
        outH = longSide;
    } else {
        outW = longSide;
        outH = shortSide;
    }
}

} // namespace opd_cam_face_bridge
