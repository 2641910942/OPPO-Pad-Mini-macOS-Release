// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (Gate C, ASan+UBSan) for OPDFaceCore.h.

#include "../tools/tablet/OPDFace/OPDFaceCore.h"
#include "../tools/tablet/OPDCamera/OPDCameraFaceBridgeProto.h"
#include "../tools/tablet/OPDUnlock/OPDUnlockCore.h"
#include "../tools/tablet/OPDUnlock/OPDCurtainPolicy.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

using namespace opd_face;

static int gPass = 0;
static int gFail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (cond) {                                                                \
            gPass++;                                                               \
        } else {                                                                   \
            gFail++;                                                               \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        }                                                                          \
    } while (0)

static void testUmeyamaSimilarityTransform() {
    // Ground truth transform: scale=2.5, rotate=+30 deg, translate=(+120, -40)
    const double sTrue = 2.5;
    const double theta = 30.0 * M_PI / 180.0;
    const double c = std::cos(theta), s = std::sin(theta);
    const double tx = 120.0, ty = -40.0;

    // Construct src points such that dst = sTrue * R(theta) * src + t
    // Invert: src = (1/sTrue) * R(-theta) * (dst - t)
    float src[5][2];
    for (int i = 0; i < 5; ++i) {
        const double ux = kArcFaceDst5[i][0] - tx;
        const double uy = kArcFaceDst5[i][1] - ty;
        src[i][0] = static_cast<float>(( c * ux + s * uy) / sTrue);
        src[i][1] = static_cast<float>((-s * ux + c * uy) / sTrue);
    }

    const SimilarityTransform2x3 tf = estimateSimilarityTransform5(src);
    CHECK(tf.valid, "Umeyama valid");
    CHECK(std::fabs(tf.m[0][0] - sTrue * c) < 1e-4, "m00 matches scale*cos");
    CHECK(std::fabs(tf.m[0][1] - (-sTrue * s)) < 1e-4, "m01 matches -scale*sin");
    CHECK(std::fabs(tf.m[1][0] - sTrue * s) < 1e-4, "m10 matches scale*sin");
    CHECK(std::fabs(tf.m[1][1] - sTrue * c) < 1e-4, "m11 matches scale*cos");
    CHECK(std::fabs(tf.m[0][2] - tx) < 1e-3, "tx matches");
    CHECK(std::fabs(tf.m[1][2] - ty) < 1e-3, "ty matches");

    // Reprojection residual must be ~0
    double maxErr = 0.0;
    for (int i = 0; i < 5; ++i) {
        const double px = tf.m[0][0] * src[i][0] + tf.m[0][1] * src[i][1] + tf.m[0][2];
        const double py = tf.m[1][0] * src[i][0] + tf.m[1][1] * src[i][1] + tf.m[1][2];
        maxErr = std::max(maxErr, std::hypot(px - kArcFaceDst5[i][0], py - kArcFaceDst5[i][1]));
    }
    CHECK(maxErr < 1e-3, "Umeyama reprojection residual < 1e-3 px");

    // Degenerate identical points must fail cleanly without NaN
    float deg[5][2] = {{10, 10}, {10, 10}, {10, 10}, {10, 10}, {10, 10}};
    CHECK(!estimateSimilarityTransform5(deg).valid, "Degenerate landmarks rejected");
}

static void testYuNetDecodeAndNms() {
    const int padW = 64, padH = 64;
    // Stride 8 -> 8x8=64 cells; Stride 16 -> 4x4=16; Stride 32 -> 2x2=4
    std::vector<float> cls8(64, 0.0f), obj8(64, 0.0f), bbox8(64 * 4, 0.0f), kps8(64 * 10, 0.0f);
    std::vector<float> cls16(16, 0.0f), obj16(16, 0.0f), bbox16(16 * 4, 0.0f), kps16(16 * 10, 0.0f);
    std::vector<float> cls32(4, 0.0f), obj32(4, 0.0f), bbox32(4 * 4, 0.0f), kps32(4 * 10, 0.0f);

    // Place a strong face at stride=16 cell (r=1, c=2) -> idx=6
    // cx = (2 + 0.5)*16 = 40, cy = (1 + 0.25)*16 = 20, bw = exp(0)*16 = 16, bh = exp(ln(2))*16 = 32
    cls16[6] = 0.81f;
    obj16[6] = 1.00f; // sqrt(0.81) = 0.90
    bbox16[6 * 4 + 0] = 0.5f;
    bbox16[6 * 4 + 1] = 0.25f;
    bbox16[6 * 4 + 2] = 0.0f;
    bbox16[6 * 4 + 3] = std::log(2.0f);
    kps16[6 * 10 + 0] = 0.1f; // re_x = (2+0.1)*16 = 33.6
    kps16[6 * 10 + 1] = 0.2f; // re_y = (1+0.2)*16 = 19.2

    // Place a weaker overlapping duplicate at stride=8 cell (r=2, c=5) -> idx=21
    cls8[21] = 0.64f;
    obj8[21] = 1.00f; // score = 0.80
    bbox8[21 * 4 + 0] = 0.0f;  // cx = 40
    bbox8[21 * 4 + 1] = 0.5f;  // cy = 20
    bbox8[21 * 4 + 2] = std::log(2.0f); // bw = 16
    bbox8[21 * 4 + 3] = std::log(4.0f); // bh = 32

    YuNetScaleOutputs scales[3] = {
        {8,  cls8.data(),  obj8.data(),  bbox8.data(),  kps8.data()},
        {16, cls16.data(), obj16.data(), bbox16.data(), kps16.data()},
        {32, cls32.data(), obj32.data(), bbox32.data(), kps32.data()},
    };

    const auto faces = decodeYuNetOutputs(scales, padW, padH, 0.65f, 0.30f, 10);
    CHECK(faces.size() == 1u, "NMS collapsed overlapping duplicate");
    if (faces.size() == 1u) {
        CHECK(std::fabs(faces[0].score - 0.90f) < 1e-5f, "Stronger score kept");
        CHECK(std::fabs(faces[0].x - 32.0f) < 1e-4f, "x1 = cx - w/2");
        CHECK(std::fabs(faces[0].y - 4.0f)  < 1e-4f, "y1 = cy - h/2");
        CHECK(std::fabs(faces[0].w - 16.0f) < 1e-4f, "w = 16");
        CHECK(std::fabs(faces[0].h - 32.0f) < 1e-4f, "h = 32");
        CHECK(std::fabs(faces[0].landmarks[0][0] - 33.6f) < 1e-4f, "landmark 0 x");
        CHECK(std::fabs(faces[0].landmarks[0][1] - 19.2f) < 1e-4f, "landmark 0 y");
    }
}

static void testMiniFasCropAndSoftmax() {
    // Exact check against upstream Silent-Face-Anti-Spoofing _get_new_box
    const CropRect r = computeMiniFasCropRect(320, 240, 100.0f, 60.0f, 80.0f, 100.0f, 2.7f);
    CHECK(r.valid, "MiniFAS crop valid");
    // effScale = min(239/100=2.39, 319/80=3.9875, 2.7) = 2.39 -> newH = 239, newW = 191.2
    CHECK(r.y1 == 0 && r.y2 == 239, "MiniFAS y clamped to [0, 239]");
    CHECK(r.x1 >= 0 && r.x2 <= 319 && (r.x2 - r.x1) >= 190, "MiniFAS x width preserved");

    // Softmax numerical stability with large logits
    const float bigLogits[3] = {1000.0f, 1003.0f, 999.0f};
    const LivenessResult lv = decodeMiniFasLogits(bigLogits);
    CHECK(lv.valid, "Softmax finite on large logits");
    CHECK(lv.labelIdx == 1, "Class 1 (Real) wins");
    CHECK(lv.realScore > 0.93f && lv.realScore < 0.95f, "Real probability ~0.936");

    const float spoofLogits[3] = {5.0f, 1.0f, 0.5f};
    const LivenessResult sp = decodeMiniFasLogits(spoofLogits);
    CHECK(sp.valid && sp.labelIdx == 0 && sp.realScore < 0.05f, "Spoof class 0 rejected");
}

static void testEmbeddingAndAuthSession() {
    float rawA[kSFaceEmbedDim] = {};
    float rawB[kSFaceEmbedDim] = {};
    float rawC[kSFaceEmbedDim] = {};
    for (int i = 0; i < kSFaceEmbedDim; ++i) {
        rawA[i] = static_cast<float>((i % 7) - 3);
        rawB[i] = rawA[i] * 3.5f; // identical direction -> cos = 1.0
        rawC[i] = -rawA[i];       // opposite direction -> cos = -1.0
    }
    FaceEmbedding a, b, c;
    CHECK(l2NormalizeEmbedding(rawA, a), "normalize A");
    CHECK(l2NormalizeEmbedding(rawB, b), "normalize B");
    CHECK(l2NormalizeEmbedding(rawC, c), "normalize C");
    CHECK(std::fabs(cosineSimilarity(a, b) - 1.0f) < 1e-5f, "same vector cos=1");
    CHECK(std::fabs(cosineSimilarity(a, c) + 1.0f) < 1e-5f, "opposite vector cos=-1");

    // Auth session: requires 2 consecutive live hits
    FaceSessionConfig cfg;
    cfg.requiredHits = 2u;
    cfg.maxSpoofRejects = 2u;
    cfg.maxMismatchRejects = 3u;
    cfg.timeoutMs = 3000u;

    FaceAuthSession sess(cfg);
    FaceFrameObservation hit{100, true, 0.9f, true, 1, 0.95f, true, 0.65f};
    FaceFrameObservation noFace{150, false, 0.0f, false, -1, 0.0f, false, -1.0f};
    CHECK(sess.evaluate(hit) == FaceSessionVerdict::Continue, "1st hit continues");
    CHECK(sess.evaluate(noFace) == FaceSessionVerdict::Continue && sess.consecutiveHits() == 0u,
          "noFace resets consecutive hit streak");
    CHECK(sess.evaluate(hit) == FaceSessionVerdict::Continue, "hit 1 after gap");
    CHECK(sess.evaluate(hit) == FaceSessionVerdict::Unlocked, "hit 2 unlocks");

    // Spoof lockout after 2 spoof frames
    sess.reset();
    FaceFrameObservation spoof{200, true, 0.9f, true, 0, 0.12f, true, 0.80f};
    CHECK(sess.evaluate(spoof) == FaceSessionVerdict::Continue, "1st spoof warns");
    CHECK(sess.evaluate(spoof) == FaceSessionVerdict::RejectedSpoof, "2nd spoof hard-locks");

    // Timeout after deadline even without faces
    sess.reset();
    FaceFrameObservation late{3000, false, 0.0f, false, -1, 0.0f, false, -1.0f};
    CHECK(sess.evaluate(late) == FaceSessionVerdict::TimedOut, "timeout enforced");
}

static void testRaw10ToUprightBgrSmoke() {
    // 16x12 RAW10 synthetic buffer -> 8x6 sensor quads -> 8x6 BGR (rot=0) and 6x8 BGR (rot=270)
    const uint32_t rawW = 16u, rawH = 12u;
    const uint32_t stride = opd2515_cam::raw10Stride16(rawW);
    std::vector<uint8_t> raw(stride * rawH, 0x80u);
    opd2515_isp::IspState st{};
    std::vector<uint8_t> bgr0(8u * 6u * 3u, 0u);
    std::vector<uint8_t> bgr270(6u * 8u * 3u, 0u);

    CHECK(debayerRaw10ToUprightBgr(raw.data(), rawW, rawH, stride, 65u, 0u, 8u, 6u, bgr0.data(), &st),
          "RAW10->BGR rot=0 succeeds");
    CHECK(debayerRaw10ToUprightBgr(raw.data(), rawW, rawH, stride, 65u, 270u, 6u, 8u, bgr270.data(), &st),
          "RAW10->BGR rot=270 succeeds");
    CHECK(bgr0[0] > 0u && bgr0[1] > 0u && bgr0[2] > 0u, "non-black BGR output");
}

static void testFaceBridgePolicyAndSanitize() {
    using namespace opd_cam_face_bridge;
    CHECK(peerMayUseFaceBridge(0u, kAllowedUnlockDaemon), "root opd-unlockd allowed");
    CHECK(peerMayUseFaceBridge(0u, kAllowedFaceWorker), "root opd-face-worker allowed");
    CHECK(!peerMayUseFaceBridge(501u, kAllowedFaceWorker), "non-root user refused");
    CHECK(!peerMayUseFaceBridge(0u, "/tmp/evil"), "untrusted root binary refused");
    CHECK(!peerMayUseFaceBridge(0u, ""), "empty path refused");

    // Username validation & path derivation (blocks traversal / injection)
    CHECK(isSafeUnixUsername("macos"), "normal username allowed");
    CHECK(!isSafeUnixUsername("../root"), "path traversal rejected");
    CHECK(!isSafeUnixUsername("a/b"), "slash in username rejected");
    CHECK(!isSafeUnixUsername(""), "empty username rejected");
    CHECK(bridgeSockPathForUser("macos") == "/Users/macos/Library/OPDCamera/face-bridge.sock",
          "user-scoped bridge sock path");

    // Mutual authentication: client verifies server is genuinely OPDCamera.systemextension
    const std::string goodSrv = "/Users/macos/Library/OPDCamera/OPDCamera.systemextension/Contents/MacOS/OPDCamera";
    CHECK(peerIsTrustedCameraExtension(501u, 501u, goodSrv, "macos"), "exact OPDCamera server accepted");
    CHECK(!peerIsTrustedCameraExtension(501u, 501u, "/tmp/fake_cam", "macos"), "spoofed server path rejected");
    CHECK(!peerIsTrustedCameraExtension(502u, 501u, goodSrv, "macos"), "wrong server UID rejected");
    CHECK(!peerIsTrustedCameraExtension(0u, 0u, goodSrv, "macos"), "root UID<500 server rejected");

    BridgeRequest req{kReqMagic, kProtoVersion, 9999u, 999999u, 2000u, 0u};
    const BridgeRequest san = sanitizeBridgeRequest(req);
    CHECK(san.maxFrames == kMaxFrames, "maxFrames clamped to hard upper bound");
    CHECK(san.timeoutMs == kMaxSessionMs, "timeoutMs clamped to hard upper bound");
    CHECK(san.detEdge == kMaxDetEdge, "detEdge clamped");

    uint32_t w = 0, h = 0;
    computeBridgeDims(0u, 320u, w, h);
    CHECK(w == 320u && h == 240u, "landscape bridge dims 320x240");
    computeBridgeDims(270u, 320u, w, h);
    CHECK(w == 240u && h == 320u, "portrait bridge dims 240x320");

    // 4-way display rotation passthrough flags & fallback to kernel rotation
    CHECK(encodeDisplayRotFlags(false, 90u) == 0u, "no-override encodes 0 flags");
    CHECK(resolveEffectiveDisplayRot(0u, 270u) == 270u, "no-override falls back to kernel rot");
    CHECK(resolveEffectiveDisplayRot(0u, 450u) == 90u, "kernel rot normalized modulo 360");
    for (uint32_t deg : {0u, 90u, 180u, 270u}) {
        const uint32_t fl = encodeDisplayRotFlags(true, deg);
        CHECK((fl & kFlagHasDisplayRot) != 0u, "override sets kFlagHasDisplayRot");
        CHECK(resolveEffectiveDisplayRot(fl, 90u) == deg, "override wins over kernel rot");
    }
    // Verify front sensor mount via production computeUprightRotationCw across all 4 orientations:
    // Front (SC820CS): disp=0 -> 270 (portrait), disp=90 -> 180 (landscape),
    //                  disp=180 -> 90 (portrait), disp=270 -> 0 (landscape)
    const uint32_t expectedRot[4] = {270u, 180u, 90u, 0u};
    const uint32_t expectedW[4]   = {240u, 320u, 240u, 320u};
    const uint32_t expectedH[4]   = {320u, 240u, 320u, 240u};
    for (int i = 0; i < 4; ++i) {
        const uint32_t disp = static_cast<uint32_t>(i * 90);
        const uint32_t effDisp = resolveEffectiveDisplayRot(encodeDisplayRotFlags(true, disp), 0u);
        const uint32_t rotCw = opd2515_cam::computeUprightRotationCw(opd2515_cam::kCamFront, effDisp);
        CHECK(rotCw == expectedRot[i], "front camera computeUprightRotationCw exact angle");
        computeBridgeDims(rotCw, 320u, w, h);
        CHECK(w == expectedW[i] && h == expectedH[i], "bridge dims match display orientation");
    }

    // Verify debayerRaw10ToUprightBgr (mirrorX=true) quadrant spatial parity against
    // debayerRaw10ToNv12 (mirrorX=true) across all 4 rotations using a bright top-left quadrant pattern.
    const uint32_t rawW = 32u, rawH = 24u;
    const uint32_t stride = opd2515_cam::raw10Stride16(rawW);
    std::vector<uint8_t> raw(stride * rawH, 0x10u);
    for (uint32_t y = 0; y < rawH / 2u; ++y) {
        for (uint32_t x = 0; x < rawW / 2u; ++x) {
            const uint32_t grp = x >> 2;
            const uint32_t lane = x & 3u;
            raw[y * stride + grp * 5u + lane] = 0xE0u;
        }
    }
    for (uint32_t rotCw : {0u, 90u, 180u, 270u}) {
        const uint32_t outW = (rotCw == 90u || rotCw == 270u) ? 12u : 16u;
        const uint32_t outH = (rotCw == 90u || rotCw == 270u) ? 16u : 12u;
        opd2515_isp::IspState stBgr{}, stNv12{};
        std::vector<uint8_t> bgr(outW * outH * 3u, 0u);
        std::vector<uint8_t> yPlane(outW * outH, 0u);
        std::vector<uint8_t> uvPlane(outW * (outH / 2u), 128u);
        CHECK(debayerRaw10ToUprightBgr(raw.data(), rawW, rawH, stride, 0u, rotCw, outW, outH,
                                       bgr.data(), &stBgr, /*mirrorX=*/true),
              "4-rot parity BGR succeeds");
        CHECK(opd2515_isp::debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 0u, rotCw,
                                              yPlane.data(), outW, uvPlane.data(), outW,
                                              outW, outH, &stNv12, /*mirrorX=*/true),
              "4-rot parity NV12 succeeds");
        // Find brightest quadrant (TL=0, TR=1, BL=2, BR=3) in BGR vs NV12 Y plane
        double sumBgr[4] = {}, sumNv[4] = {};
        for (uint32_t py = 0; py < outH; ++py) {
            for (uint32_t px = 0; px < outW; ++px) {
                const int q = ((py >= outH / 2u) ? 2 : 0) + ((px >= outW / 2u) ? 1 : 0);
                const size_t idx = (static_cast<size_t>(py) * outW + px) * 3u;
                sumBgr[q] += bgr[idx] + bgr[idx + 1u] + bgr[idx + 2u];
                sumNv[q]  += yPlane[static_cast<size_t>(py) * outW + px];
            }
        }
        int bestBgr = 0, bestNv = 0;
        for (int q = 1; q < 4; ++q) {
            if (sumBgr[q] > sumBgr[bestBgr]) bestBgr = q;
            if (sumNv[q]  > sumNv[bestNv])   bestNv  = q;
        }
        CHECK(bestBgr == bestNv, "BGR & NV12 mirrored brightest quadrant matches across all 4 rotations");
    }
}

static void testHeadPoseAndRingSectors() {
    FaceBox f;
    f.x = 60.0f; f.y = 60.0f; f.w = 120.0f; f.h = 160.0f;
    // Neutral frontal landmarks inside 240x320 frame
    f.landmarks[0][0] = 90.0f;  f.landmarks[0][1] = 120.0f; // left-in-img eye
    f.landmarks[1][0] = 150.0f; f.landmarks[1][1] = 120.0f; // right-in-img eye
    f.landmarks[2][0] = 120.0f; f.landmarks[2][1] = 154.0f; // nose centered
    f.landmarks[3][0] = 98.0f;  f.landmarks[3][1] = 190.0f; // left mouth
    f.landmarks[4][0] = 142.0f; f.landmarks[4][1] = 190.0f; // right mouth

    const HeadPoseEstimate p0 = estimateHeadPose5(f, 240, 320);
    CHECK(p0.valid, "frontal pose valid");
    CHECK(std::fabs(p0.yaw) < 0.05f && std::fabs(p0.pitch) < 0.15f, "frontal yaw/pitch near zero");
    CHECK(classifyPoseRingSector(p0.yaw, p0.pitch) == -1, "frontal classified as center (-1)");

    // Turned right (nose shifts toward right eye) -> sector 0
    f.landmarks[2][0] = 138.0f;
    const HeadPoseEstimate pR = estimateHeadPose5(f, 240, 320);
    CHECK(pR.yaw > 0.4f && classifyPoseRingSector(pR.yaw, pR.pitch) == 0, "right turn -> sector 0");

    // Looking up (nose shifts up toward eye line) -> sector 2
    f.landmarks[2][0] = 120.0f;
    f.landmarks[2][1] = 132.0f;
    const HeadPoseEstimate pU = estimateHeadPose5(f, 240, 320);
    CHECK(pU.pitch < -0.3f && classifyPoseRingSector(pU.yaw, pU.pitch) == 2, "look up -> sector 2");

    // Looking down -> sector 6
    f.landmarks[2][1] = 175.0f;
    const HeadPoseEstimate pD = estimateHeadPose5(f, 240, 320);
    CHECK(pD.pitch > 0.3f && classifyPoseRingSector(pD.yaw, pD.pitch) == 6, "look down -> sector 6");
}

static void testSleepWakePowerPolicy() {
    FaceWakePolicyConfig cfg;
    cfg.initialLockGraceMs = 350u;
    cfg.manualRetryCooldownMs = 600u;
    FaceWakePolicy pol(cfg);

    // Scenario 1: Power-key lock while screen on -> turns off at 200ms -> ZERO camera power-ups!
    pol.onLockScreenInvoked(1000u, true, false, 10u);
    CHECK(pol.evaluate({1100u, true, false, 10u, true, false}) == FaceWakeAction::Idle,
          "grace window delays immediate lock scan");
    CHECK(pol.evaluate({1200u, true, true, 10u, true, false}) == FaceWakeAction::Idle,
          "screenOff during grace suppresses scan");
    CHECK(pol.evaluate({5000u, true, true, 10u, true, false}) == FaceWakeAction::Idle,
          "still idle during prolonged sleep");

    // Wake up from sleep (screenOff 1->0, epoch 10->11) -> IMMEDIATE 0ms scan, strictly ONCE!
    CHECK(pol.evaluate({5005u, true, false, 11u, true, false}) == FaceWakeAction::StartAutoScan,
          "real wake triggers immediate one-shot scan");
    CHECK(pol.evaluate({5500u, true, false, 11u, true, false}) == FaceWakeAction::Idle,
          "same wake epoch never re-triggers automatically");

    // Mid-scan screenOff immediately requests abort!
    CHECK(pol.evaluate({5600u, true, true, 11u, true, true}) == FaceWakeAction::AbortActiveScan,
          "mid-scan screenOff aborts camera immediately");

    // Next wake (epoch 12) re-arms one-shot trigger
    CHECK(pol.evaluate({9000u, true, false, 12u, true, false}) == FaceWakeAction::StartAutoScan,
          "next wake epoch triggers fresh one-shot scan");

    // Manual retry respects cooldown and refuses while screenOff
    CHECK(!pol.canManualRetry(9100u, true, true, false), "manual retry refused when screenOff");
    CHECK(pol.canManualRetry(9100u, false, true, false), "first manual retry allowed");
    CHECK(!pol.canManualRetry(9300u, false, true, false), "manual retry debounced inside cooldown");
    CHECK(pol.canManualRetry(9800u, false, true, false), "manual retry allowed after cooldown");

    // Explicit onScreenSleep() re-arms next wake even if hwEpoch did not advance
    pol.onScreenSleep();
    CHECK(pol.evaluate({10000u, true, false, 12u, true, false}) == FaceWakeAction::StartAutoScan,
          "onScreenSleep re-arms wake scan even on same epoch");

    // Fallback when hwValid == false: onScreenSleep() -> wake still recovers cleanly
    FaceWakePolicy polNoHw(cfg);
    polNoHw.onLockScreenInvoked(1000u, false, false, 0u);
    polNoHw.onScreenSleep();
    CHECK(polNoHw.evaluate({2000u, false, false, 0u, true, false}) == FaceWakeAction::StartAutoScan,
          "hwValid=false recovers from onScreenSleep on wake");
    CHECK(polNoHw.evaluate({2500u, false, false, 0u, true, false}) == FaceWakeAction::Idle,
          "hwValid=false does not loop-scan after recovery");

    // Exact grace boundary: nowMs == invokeMs + grace - 1 stays Idle; == invokeMs + grace starts
    FaceWakePolicy polB(cfg);
    polB.onLockScreenInvoked(2000u, true, false, 1u);
    CHECK(polB.evaluate({2349u, true, false, 1u, true, false}) == FaceWakeAction::Idle,
          "grace boundary -1ms stays idle");
    CHECK(polB.evaluate({2350u, true, false, 1u, true, false}) == FaceWakeAction::StartAutoScan,
          "grace boundary exact ms starts scan");
}

static void testTemplateFileValidation() {
    const std::string tmpPath = "/tmp/opd_face_test_bad_tpl.bin";
    // NaN embedding must be rejected by loadTemplatesFile
    {
        FILE *fp = std::fopen(tmpPath.c_str(), "wb");
        const uint32_t hdr[4] = { kTemplateMagic, kTemplateVersion, 1u, kSFaceEmbedDim };
        float vals[kSFaceEmbedDim] = {};
        vals[0] = std::nanf("");
        std::fwrite(hdr, sizeof(hdr), 1, fp);
        std::fwrite(vals, sizeof(float), kSFaceEmbedDim, fp);
        std::fclose(fp);
        std::vector<FaceEmbedding> out;
        CHECK(!loadTemplatesFile(tmpPath, out), "NaN template file rejected");
    }
    // Zero-norm embedding must be rejected
    {
        FILE *fp = std::fopen(tmpPath.c_str(), "wb");
        const uint32_t hdr[4] = { kTemplateMagic, kTemplateVersion, 1u, kSFaceEmbedDim };
        float vals[kSFaceEmbedDim] = {};
        std::fwrite(hdr, sizeof(hdr), 1, fp);
        std::fwrite(vals, sizeof(float), kSFaceEmbedDim, fp);
        std::fclose(fp);
        std::vector<FaceEmbedding> out;
        CHECK(!loadTemplatesFile(tmpPath, out), "zero-norm template file rejected");
    }
    std::remove(tmpPath.c_str());
}

static void testFaceVaultAndRamSession() {
    using namespace opd_unlock;
    std::vector<uint8_t> raw(2u * kFaceEmbedBytes, 0x3cu);
    uint8_t salt[kSaltLen], iv[kIvLen];
    for (size_t i = 0; i < kSaltLen; ++i) salt[i] = static_cast<uint8_t>(i + 1u);
    for (size_t i = 0; i < kIvLen; ++i) iv[i] = static_cast<uint8_t>(i + 0x20u);

    FaceVaultEnvelope env;
    CHECK(encryptFaceTemplates(raw, 2u, "macos", "HW-UUID-1234", true, true, salt, iv, env),
          "encryptFaceTemplates succeeds");
    const std::string json = serializeFaceVaultJson(env);
    FaceVaultEnvelope parsed;
    CHECK(parseFaceVaultJson(json, parsed), "parseFaceVaultJson roundtrip");

    std::vector<uint8_t> dec;
    CHECK(decryptFaceTemplates(parsed, "HW-UUID-1234", dec) && dec == raw,
          "decryptFaceTemplates matches original blob");
    // Tampering ciphertext or wrong hardware UUID MUST fail GCM authentication
    CHECK(!decryptFaceTemplates(parsed, "WRONG-UUID", dec), "wrong hwUuid rejected");
    parsed.ciphertext[0] ^= 0x01u;
    CHECK(!decryptFaceTemplates(parsed, "HW-UUID-1234", dec), "tampered template ciphertext rejected");

    // RAM-only session secret lifecycle
    RamFaceSession ram;
    CHECK(!ram.isArmed("macos", 1000), "cold boot starts disarmed");
    ram.arm("macos", "secret-pass", 1000);
    std::string outPass;
    CHECK(ram.copyPasswordIfArmed("macos", 1500, outPass) && outPass == "secret-pass", "armed copies password");
    CHECK(!ram.isArmed("other", 1500), "wrong username rejected");
    CHECK(!ram.isArmed("macos", 999), "clock rollback disarms RAM session");

    // Re-arm and verify TTL expiry
    ram.arm("macos", "secret-pass", 1000);
    CHECK(!ram.isArmed("macos", 1000 + kFaceRamDefaultTtlSec), "24h TTL disarms RAM session");

    // Re-arm and verify 5 consecutive failures auto-disarm
    ram.arm("macos", "secret-pass", 2000);
    for (uint32_t i = 0; i < kFaceMaxConsecutiveFails - 1u; ++i) {
        CHECK(!ram.recordFaceFailure(), "failure below cap stays armed");
    }
    CHECK(ram.recordFaceFailure(), "5th consecutive failure disarms RAM session");
    CHECK(!ram.isArmed("macos", 2010), "disarmed after 5 failures");

    // set_face_prefs authorization gate (controlCentre cannot weaken security without password)
    PeerRights rootRights = peerRights(0u, "/usr/local/bin/opd-unlock-ctl");
    PeerRights ccRights   = peerRights(501u, kControlCentreProgram);
    PeerRights randRights = peerRights(501u, "/tmp/random");
    CHECK(mayMutateFacePrefs(rootRights, true, true, false), "root always allowed");
    CHECK(mayMutateFacePrefs(ccRights, false, false, false), "controlCentre may disable face / enable liveness without pw");
    CHECK(!mayMutateFacePrefs(ccRights, false, true, false), "controlCentre CANNOT disable liveness without pw");
    CHECK(!mayMutateFacePrefs(ccRights, true, false, false), "controlCentre CANNOT enable face without pw");
    CHECK(mayMutateFacePrefs(ccRights, true, true, true), "controlCentre allowed with verified macOS pw");
    CHECK(!mayMutateFacePrefs(randRights, false, false, true), "random process always refused");

    // PendingFaceUnlockHold (iOS Face ID swipe-up-to-unlock hold & sleep/timeout auto-wipe)
    PendingFaceUnlockHold hold;
    std::string outU, outP;
    CHECK(!hold.isArmed() && !hold.isValid(1000u), "fresh hold starts disarmed");
    hold.arm("macos", std::string("pw123"), 1000u);
    CHECK(hold.isArmed() && hold.isValid(1000u), "hold armed & valid immediately");
    CHECK(hold.isValid(30999u), "hold valid 1ms before 30s timeout");
    CHECK(hold.isArmed() && !hold.isValid(31000u), "at exact 30s expiry isArmed stays true until clear() so UI resets");
    CHECK(!hold.consume(31000u, outU, outP) && outP.empty() && !hold.isArmed(), "expired consume clears armed flag");

    // Re-arm and test one-shot consume
    hold.arm("macos", std::string("pw123"), 5000u);
    CHECK(hold.consume(6000u, outU, outP) && outU == "macos" && outP == "pw123" && !hold.isArmed(),
          "valid hold consumes once and disarms");
    CHECK(!hold.consume(6001u, outU, outP) && outP.empty(), "second consume fails after wipe");

    // Re-arm and test sleep/clear wipe & clock-rollback rejection
    hold.arm("macos", std::string("pw123"), 8000u);
    CHECK(!hold.isValid(7999u), "clock rollback invalidates hold");
    hold.clear();
    CHECK(!hold.isArmed() && !hold.isValid(8001u) && !hold.consume(8001u, outU, outP),
          "sleep clear wipes hold immediately");
}

static void testCurtainPolicyAndIronRules() {
    using namespace opd_curtain;
    CurtainConfig cfg; // uses exact defaults: 12s autoScreenOff, 4h maxSleep, 35s kFaceVerifiedTokenTtlMs, 5 fails
    CHECK(cfg.faceTokenTtlMs == kFaceVerifiedTokenTtlMs && cfg.faceTokenTtlMs == 35000ULL,
          "default server faceTokenTtlMs is 35s");

    CurtainPolicy pol(cfg);
    CHECK(!pol.isActive(), "curtain starts inactive");
    pol.activate(1234, 501u, 999888ULL, 10000ULL, 42ULL);
    CHECK(pol.isActive(), "curtain activates");
    CHECK(pol.isOwner(1234, 501u, 999888ULL), "exact owner verified");
    CHECK(!pol.isOwner(1234, 501u, 111111ULL), "reused PID with different birth rejected");
    CHECK(!pol.isOwner(9999, 501u, 999888ULL), "wrong PID rejected");

    // One-shot face token lifecycle & screenOff immediate wipe
    const uint64_t tok1 = pol.issueFaceVerifiedToken(15000ULL, 0xCAFEBABEULL);
    CHECK(tok1 == 0xCAFEBABEULL, "face token issued");
    CHECK(!pol.consumeFaceVerifiedToken(0xDEADBEEFULL, 16000ULL), "wrong token rejected");
    CHECK(pol.consumeFaceVerifiedToken(tok1, 16000ULL), "valid token consumed once");
    CHECK(!pol.consumeFaceVerifiedToken(tok1, 16001ULL), "token replay rejected");

    const uint64_t tok2 = pol.issueFaceVerifiedToken(20000ULL, 0x12345678ULL);
    pol.onScreenOff();
    CHECK(!pol.consumeFaceVerifiedToken(tok2, 20500ULL), "screenOff immediately invalidates face token");

    // Exact 35s server TTL boundary: +34999ms valid, +35000ms expired
    const uint64_t tok3a = pol.issueFaceVerifiedToken(30000ULL, 0x87654321ULL);
    CHECK(pol.consumeFaceVerifiedToken(tok3a, 64999ULL), "token valid at +34999ms (< 35s TTL)");
    const uint64_t tok3b = pol.issueFaceVerifiedToken(30000ULL, 0x87654322ULL);
    CHECK(!pol.consumeFaceVerifiedToken(tok3b, 65000ULL), "token expires at exact +35000ms server TTL");
    CHECK(pol.issueFaceVerifiedToken(30000ULL, 0ULL) == 0ULL, "CSPRNG nonce=0 fails closed");
    CHECK(pol.secondsUntilAutoScreenOff(5ULL, 5ULL, 5ULL, 15000ULL) == 7ULL, "secondsUntilAutoScreenOff exact");

    // Iron Rule #6: Zero-wakeup passive sleep-duration & failure escalation
    CHECK(pol.checkPassiveEscalation(10000ULL + 3ULL * 3600ULL * 1000ULL, 0u) == EscalationReason::None,
          "3h sleep keeps face armed");
    CHECK(pol.checkPassiveEscalation(10000ULL + 4ULL * 3600ULL * 1000ULL, 0u) == EscalationReason::SleepDuration,
          "4h sleep triggers passive PIN escalation");
    CHECK(pol.checkPassiveEscalation(20000ULL, 5u) == EscalationReason::ConsecutiveFails,
          "5 consecutive face fails trigger PIN escalation");
    CHECK(pol.checkPassiveEscalation(9999ULL, 0u) == EscalationReason::ClockRollback,
          "monotonic rollback triggers escalation");

    // Iron Rule #4: 12s lockscreen auto-screen-off
    CHECK(!pol.shouldAutoScreenOff(false, true, 11ULL, 11ULL, 11ULL, 22000ULL),
          "11s idle does not screen-off yet");
    CHECK(pol.shouldAutoScreenOff(false, true, 12ULL, 12ULL, 12ULL, 22000ULL),
          "12s idle with hwClear triggers auto-screen-off");
    CHECK(!pol.shouldAutoScreenOff(true, true, 30ULL, 30ULL, 30ULL, 50000ULL),
          "already screenOff never submits again");
    CHECK(!pol.shouldAutoScreenOff(false, false, 30ULL, 30ULL, 30ULL, 50000ULL),
          "hwClear=false (DP/camera/inputBusy) vetoes auto-screen-off");
    pol.recordTouch(45000ULL);
    CHECK(!pol.shouldAutoScreenOff(false, true, 30ULL, 30ULL, 30ULL, 50000ULL),
          "recent curtain touch resets 12s auto-screen-off timer");
    CHECK(pol.shouldAutoScreenOff(false, true, 30ULL, 30ULL, 30ULL, 57000ULL),
          "12s after last curtain touch triggers auto-screen-off");

    // Root state file wire format + pack/unpack Darwin notify state
    const std::string wire = serializeCurtainStateFile(true, 4321, 501u, 77ULL);
    bool act = false; int32_t pid = -1; uint32_t uid = 0u; uint64_t ep = 0ULL;
    CHECK(parseCurtainStateFile(wire, act, pid, uid, ep) && act && pid == 4321 && uid == 501u && ep == 77ULL,
          "curtain state file round-trips");
    CHECK(!parseCurtainStateFile("active=1 pid=1 uid=0 epoch=1\n", act, pid, uid, ep),
          "active curtain rejects invalid PID/root UID");

    const uint64_t packed = packScreenNotifyState(12345ULL, true);
    uint64_t outEp = 0ULL; bool outOff = false;
    unpackScreenNotifyState(packed, outEp, outOff);
    CHECK(outEp == 12345ULL && outOff, "screen notify state packs/unpacks (epoch, screenOff)");

    pol.deactivate();
    CHECK(!pol.isActive(), "deactivate clears state");
}

int main() {
    testUmeyamaSimilarityTransform();
    testYuNetDecodeAndNms();
    testMiniFasCropAndSoftmax();
    testEmbeddingAndAuthSession();
    testRaw10ToUprightBgrSmoke();
    testFaceBridgePolicyAndSanitize();
    testHeadPoseAndRingSectors();
    testSleepWakePowerPolicy();
    testTemplateFileValidation();
    testFaceVaultAndRamSession();
    testCurtainPolicyAndIronRules();

    // [D2] NaN / Inf rejection in decodeYuNetOutputs & estimateSimilarityTransform5 (prevents std::sort UB!)
    {
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float pinf = std::numeric_limits<float>::infinity();
        std::vector<float> cls(4, 0.0f), obj(4, 0.0f), bbox(16, 0.0f), kps(40, 0.0f);
        cls[0] = qnan; obj[0] = 0.9f;
        cls[1] = 0.9f; obj[1] = qnan;
        cls[2] = 0.95f; obj[2] = 0.95f; bbox[8] = pinf;
        cls[3] = 0.95f; obj[3] = 0.95f; kps[30] = qnan;
        opd_face::YuNetScaleOutputs scales[3] = {};
        scales[0] = { 16, cls.data(), obj.data(), bbox.data(), kps.data() };
        auto dets = opd_face::decodeYuNetOutputs(scales, 32, 32, 0.5f, 0.3f, 10);
        CHECK(dets.empty(), "[D2] decodeYuNetOutputs rejects NaN/Inf scores, bboxes, and landmarks");

        float badLm[5][2] = { {qnan, 10}, {20, 10}, {15, 20}, {12, 30}, {18, 30} };
        auto simBad = opd_face::estimateSimilarityTransform5(badLm);
        CHECK(!simBad.valid, "[D2] estimateSimilarityTransform5 rejects NaN landmarks");
    }

    std::printf("face_host_test: PASS=%d FAIL=%d\n", gPass, gFail);
    return (gFail == 0) ? 0 : 1;
}
