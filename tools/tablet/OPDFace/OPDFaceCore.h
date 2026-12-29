// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Zero-dependency Face Detection (YuNet), Anti-Spoofing (MiniFASNetV2),
// Face Alignment + Recognition (SFace 128D), RAW10->BGR Fast ISP, and Auth State Machine Core.
//
// Compiled identically by:
//   - tests/face_host_test.cpp (Gate C host ASan+UBSan unit tests)
//   - tools/tablet/OPDFace/OPDFaceEngine.cpp & opd_face_bench.mm (S1 benchmark & future opd-unlockd)

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../../board/opd2515/package/Opd2515CameraProto.h"
#include "../OPDCamera/OPDRaw10Isp.h"

namespace opd_face {

// -----------------------------------------------------------------------------
// Constants (verified verbatim from OpenCV 4.10 objdetect + Silent-Face-Anti-Spoofing)
// -----------------------------------------------------------------------------
constexpr int   kYuNetDivisor          = 32;
constexpr int   kSFaceInputW           = 112;
constexpr int   kSFaceInputH           = 112;
constexpr int   kSFaceEmbedDim         = 128;
constexpr int   kMiniFasInputW         = 80;
constexpr int   kMiniFasInputH         = 80;
constexpr float kMiniFasScaleV2        = 2.7f;
constexpr int   kMiniFasRealClassIdx   = 1;   // MiniFASNetV2: 0=fake, 1=real, 2=fake

// OpenCV FaceRecognizerSF standard ArcFace 112x112 5-point alignment template:
// [0]=right eye (viewer left), [1]=left eye (viewer right), [2]=nose tip,
// [3]=right mouth corner (viewer left), [4]=left mouth corner (viewer right).
constexpr float kArcFaceDst5[5][2] = {
    { 38.2946f, 51.6963f },
    { 73.5318f, 51.5014f },
    { 56.0252f, 71.7366f },
    { 41.5493f, 92.3655f },
    { 70.7299f, 92.2041f },
};

// Recommended thresholds (tunable via CLI / config after on-device S1 validation)
constexpr float kDefaultDetScoreThresh = 0.65f;
constexpr float kDefaultDetNmsThresh   = 0.30f;
constexpr float kDefaultLivenessThresh = 0.70f;
constexpr float kDefaultCosineThresh   = 0.42f; // OpenCV SFace official min=0.363; tighter for unlock

struct FaceBox {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float landmarks[5][2] = {};
    float score = 0.0f;
};

struct LivenessResult {
    bool  valid     = false;
    int   labelIdx  = -1;      // 1 = Real
    float probs[3]  = {};      // Softmax [p0, p1(real), p2]
    float realScore = 0.0f;    // probs[1]
};

struct FaceEmbedding {
    std::array<float, kSFaceEmbedDim> v{};
    bool valid = false;
};

struct SimilarityTransform2x3 {
    double m[2][3] = { {1.0, 0.0, 0.0}, {0.0, 1.0, 0.0} };
    bool   valid   = false;
};

struct CropRect {
    int x1 = 0;
    int y1 = 0;
    int x2 = 0; // inclusive, matching Silent-Face-Anti-Spoofing CropImage._get_new_box
    int y2 = 0; // inclusive
    bool valid = false;
};

// -----------------------------------------------------------------------------
// Fast RAW10 BGGR -> Upright BGR888 Subsampled Converter (zero NV12 intermediate)
// -----------------------------------------------------------------------------
// Converts a 1632x1224 (or 2104x1560) RAW10 frame directly into an upright BGR888 image
// of size (outW, outH) respecting tablet display rotation (0/90/180/270).
// Output dimensions preserve aspect ratio cleanly when caller picks upright (outW, outH):
//   - If rotCwDeg in {0, 180}: effective sensor aspect is (rawW/2) x (rawH/2) [landscape 4:3]
//   - If rotCwDeg in {90, 270}: effective sensor aspect is (rawH/2) x (rawW/2) [portrait 3:4]
inline bool debayerRaw10ToUprightBgr(const uint8_t *raw,
                                     uint32_t rawW, uint32_t rawH, uint32_t rawStride,
                                     uint32_t blackLevel,
                                     uint32_t rotCwDeg,
                                     uint32_t outW, uint32_t outH,
                                     uint8_t *dstBgr,
                                     opd2515_isp::IspState *st,
                                     bool mirrorX = false) {
    if (!raw || !dstBgr || !st) return false;
    if (!st->inited) opd2515_isp::initIspState(st);

    const uint32_t srcW = rawW >> 1;
    const uint32_t srcH = rawH >> 1;
    if (srcW < 4u || srcH < 4u || outW < 4u || outH < 4u) return false;
    if (rawStride < ((rawW + 3u) >> 2) * 5u) return false;

    const uint32_t rot = (rotCwDeg / 90u) * 90u % 360u;
    const uint32_t effW = (rot == 90u || rot == 270u) ? srcH : srcW;
    const uint32_t effH = (rot == 90u || rot == 270u) ? srcW : srcH;

    const uint32_t gR = st->gainRQ10;
    const uint32_t gB = st->gainBQ10;
    const uint8_t *lut = st->gammaLut;
    opd2515_isp::AwbAccum awb = {};

    std::vector<uint32_t> mapEx(outW);
    std::vector<uint32_t> mapEy(outH);
    for (uint32_t x = 0u; x < outW; ++x) {
        const uint32_t sx = mirrorX ? (outW - 1u - x) : x;
        uint32_t v = static_cast<uint32_t>((static_cast<uint64_t>(sx) * effW) / outW);
        if (v >= effW) v = effW - 1u;
        mapEx[x] = v;
    }
    for (uint32_t y = 0u; y < outH; ++y) {
        uint32_t v = static_cast<uint32_t>((static_cast<uint64_t>(y) * effH) / outH);
        if (v >= effH) v = effH - 1u;
        mapEy[y] = v;
    }

    for (uint32_t dy = 0u; dy < outH; ++dy) {
        const uint32_t ey = mapEy[dy];
        uint8_t *rowOut = dstBgr + static_cast<size_t>(dy) * outW * 3u;
        const bool sampleAwbRow = ((dy & 7u) == 0u);
        for (uint32_t dx = 0u; dx < outW; ++dx) {
            const uint32_t ex = mapEx[dx];
            uint32_t sx = 0u, sy = 0u;
            if (rot == 90u) {
                sx = ey;
                sy = srcH - 1u - ex;
            } else if (rot == 270u) {
                sx = srcW - 1u - ey;
                sy = ex;
            } else if (rot == 180u) {
                sx = srcW - 1u - ex;
                sy = srcH - 1u - ey;
            } else {
                sx = ex;
                sy = ey;
            }
            uint8_t r = 0u, g = 0u, b = 0u;
            opd2515_isp::AwbAccum *awbPtr = (sampleAwbRow && ((dx & 7u) == 0u)) ? &awb : nullptr;
            opd2515_isp::sampleBggr2x2(raw, rawStride, sx, sy, blackLevel, gR, gB, lut, &r, &g, &b, awbPtr);
            rowOut[dx * 3u + 0u] = b;
            rowOut[dx * 3u + 1u] = g;
            rowOut[dx * 3u + 2u] = r;
        }
    }
    opd2515_isp::updateIspAwb(st, awb);
    return true;
}

// -----------------------------------------------------------------------------
// YuNet Preprocessing & Postprocessing (exact match to OpenCV face_detect.cpp)
// -----------------------------------------------------------------------------
inline int yunetPaddedDim(int dim) {
    if (dim <= 0) return kYuNetDivisor;
    return ((dim - 1) / kYuNetDivisor + 1) * kYuNetDivisor;
}

// Pack BGR888 image (imgW x imgH) into NCHW float32 [1, 3, padH, padW] in BGR 0..255
// with zero-padding on right and bottom (matching OpenCV padWithDivisor + blobFromImage).
inline bool packBgrToYuNetNchw(const uint8_t *bgr, int imgW, int imgH,
                               int padW, int padH, float *outNchw) {
    if (!bgr || !outNchw || imgW <= 0 || imgH <= 0 || padW < imgW || padH < imgH) return false;
    const size_t plane = static_cast<size_t>(padW) * static_cast<size_t>(padH);
    std::memset(outNchw, 0, plane * 3u * sizeof(float));
    float *pB = outNchw;
    float *pG = outNchw + plane;
    float *pR = outNchw + plane * 2u;
    for (int y = 0; y < imgH; ++y) {
        const uint8_t *srcRow = bgr + static_cast<size_t>(y) * imgW * 3u;
        const size_t dstRow = static_cast<size_t>(y) * padW;
        for (int x = 0; x < imgW; ++x) {
            pB[dstRow + x] = static_cast<float>(srcRow[x * 3 + 0]);
            pG[dstRow + x] = static_cast<float>(srcRow[x * 3 + 1]);
            pR[dstRow + x] = static_cast<float>(srcRow[x * 3 + 2]);
        }
    }
    return true;
}

inline float boxIoU(const FaceBox &a, const FaceBox &b) {
    const float x1 = std::max(a.x, b.x);
    const float y1 = std::max(a.y, b.y);
    const float x2 = std::min(a.x + a.w, b.x + b.w);
    const float y2 = std::min(a.y + a.h, b.y + b.h);
    const float iw = std::max(0.0f, x2 - x1);
    const float ih = std::max(0.0f, y2 - y1);
    const float inter = iw * ih;
    const float areaA = std::max(0.0f, a.w) * std::max(0.0f, a.h);
    const float areaB = std::max(0.0f, b.w) * std::max(0.0f, b.h);
    const float denom = areaA + areaB - inter;
    return (denom > 1e-6f) ? (inter / denom) : 0.0f;
}

struct YuNetScaleOutputs {
    int stride = 8;
    const float *cls  = nullptr; // [rows * cols]
    const float *obj  = nullptr; // [rows * cols]
    const float *bbox = nullptr; // [rows * cols * 4]
    const float *kps  = nullptr; // [rows * cols * 10]
};

inline std::vector<FaceBox> decodeYuNetOutputs(const YuNetScaleOutputs scales[3],
                                               int padW, int padH,
                                               float scoreThresh = kDefaultDetScoreThresh,
                                               float nmsThresh = kDefaultDetNmsThresh,
                                               int topK = 50) {
    std::vector<FaceBox> candidates;
    if (!scales || padW <= 0 || padH <= 0) return candidates;

    for (int s = 0; s < 3; ++s) {
        const auto &sc = scales[s];
        if (!sc.cls || !sc.obj || !sc.bbox || !sc.kps || sc.stride <= 0) continue;
        const int cols = padW / sc.stride;
        const int rows = padH / sc.stride;
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                const size_t idx = static_cast<size_t>(r) * cols + c;
                const float rawCls = sc.cls[idx];
                const float rawObj = sc.obj[idx];
                if (!std::isfinite(rawCls) || !std::isfinite(rawObj)) continue;
                float clsScore = std::clamp(rawCls, 0.0f, 1.0f);
                float objScore = std::clamp(rawObj, 0.0f, 1.0f);
                float score = std::sqrt(clsScore * objScore);
                if (!(score >= scoreThresh)) continue;

                const float strideF = static_cast<float>(sc.stride);
                const float b0 = sc.bbox[idx * 4u + 0u];
                const float b1 = sc.bbox[idx * 4u + 1u];
                const float b2 = sc.bbox[idx * 4u + 2u];
                const float b3 = sc.bbox[idx * 4u + 3u];
                if (!std::isfinite(b0) || !std::isfinite(b1) || !std::isfinite(b2) || !std::isfinite(b3)) continue;
                const float cx = (static_cast<float>(c) + b0) * strideF;
                const float cy = (static_cast<float>(r) + b1) * strideF;
                const float bw = std::exp(std::clamp(b2, -20.0f, 20.0f)) * strideF;
                const float bh = std::exp(std::clamp(b3, -20.0f, 20.0f)) * strideF;

                FaceBox fb;
                fb.x = cx - bw * 0.5f;
                fb.y = cy - bh * 0.5f;
                fb.w = bw;
                fb.h = bh;
                fb.score = score;
                bool kpsFinite = true;
                for (int k = 0; k < 5; ++k) {
                    const float kx = sc.kps[idx * 10u + k * 2u + 0u];
                    const float ky = sc.kps[idx * 10u + k * 2u + 1u];
                    if (!std::isfinite(kx) || !std::isfinite(ky)) {
                        kpsFinite = false;
                        break;
                    }
                    fb.landmarks[k][0] = (kx + static_cast<float>(c)) * strideF;
                    fb.landmarks[k][1] = (ky + static_cast<float>(r)) * strideF;
                }
                if (!kpsFinite) continue;
                candidates.push_back(fb);
            }
        }
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const FaceBox &a, const FaceBox &b) { return a.score > b.score; });

    std::vector<FaceBox> kept;
    kept.reserve(std::min<size_t>(candidates.size(), static_cast<size_t>(std::max(1, topK))));
    std::vector<uint8_t> suppressed(candidates.size(), 0u);
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (suppressed[i]) continue;
        kept.push_back(candidates[i]);
        if (static_cast<int>(kept.size()) >= topK) break;
        for (size_t j = i + 1; j < candidates.size(); ++j) {
            if (!suppressed[j] && boxIoU(candidates[i], candidates[j]) > nmsThresh) {
                suppressed[j] = 1u;
            }
        }
    }
    return kept;
}

// Pick primary face (largest area * score, rejecting tiny background faces).
inline int selectPrimaryFace(const std::vector<FaceBox> &faces, float minFacePx = 40.0f) {
    int bestIdx = -1;
    float bestMetric = -1.0f;
    for (size_t i = 0; i < faces.size(); ++i) {
        const auto &f = faces[i];
        if (f.w < minFacePx || f.h < minFacePx) continue;
        const float metric = f.w * f.h * f.score;
        if (metric > bestMetric) {
            bestMetric = metric;
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

// -----------------------------------------------------------------------------
// Exact 2D Umeyama Similarity Transform (NO reflection, closed-form SO(2))
// -----------------------------------------------------------------------------
// Minimizes sum_i || s * R(theta) * src[i] + t - dst[i] ||^2, matching
// OpenCV FaceRecognizerSFImpl::getSimilarityTransformMatrix to machine precision.
inline SimilarityTransform2x3 estimateSimilarityTransform5(const float src[5][2],
                                                           const float dst[5][2] = kArcFaceDst5) {
    SimilarityTransform2x3 out;
    double srcMean[2] = {0.0, 0.0};
    double dstMean[2] = {0.0, 0.0};
    for (int i = 0; i < 5; ++i) {
        if (!std::isfinite(src[i][0]) || !std::isfinite(src[i][1]) ||
            !std::isfinite(dst[i][0]) || !std::isfinite(dst[i][1])) {
            return out;
        }
        srcMean[0] += src[i][0];
        srcMean[1] += src[i][1];
        dstMean[0] += dst[i][0];
        dstMean[1] += dst[i][1];
    }
    srcMean[0] *= 0.2;
    srcMean[1] *= 0.2;
    dstMean[0] *= 0.2;
    dstMean[1] *= 0.2;

    double varSrc = 0.0;
    double C = 0.0; // sum (qx*px + qy*py)
    double S = 0.0; // sum (qy*px - qx*py)
    for (int i = 0; i < 5; ++i) {
        const double px = static_cast<double>(src[i][0]) - srcMean[0];
        const double py = static_cast<double>(src[i][1]) - srcMean[1];
        const double qx = static_cast<double>(dst[i][0]) - dstMean[0];
        const double qy = static_cast<double>(dst[i][1]) - dstMean[1];
        varSrc += px * px + py * py;
        C += qx * px + qy * py;
        S += qy * px - qx * py;
    }
    if (!(varSrc >= 1e-9)) return out;

    const double norm = std::hypot(C, S);
    if (!(norm >= 1e-9)) return out;

    const double cosT = C / norm;
    const double sinT = S / norm;
    const double scale = norm / varSrc;

    const double a = scale * cosT;
    const double b = -scale * sinT;
    const double c = scale * sinT;
    const double d = scale * cosT;

    out.m[0][0] = a;
    out.m[0][1] = b;
    out.m[0][2] = dstMean[0] - (a * srcMean[0] + b * srcMean[1]);
    out.m[1][0] = c;
    out.m[1][1] = d;
    out.m[1][2] = dstMean[1] - (c * srcMean[0] + d * srcMean[1]);
    out.valid = true;
    return out;
}

inline void sampleBilinearBgr(const uint8_t *bgr, int w, int h, float fx, float fy,
                              float &outB, float &outG, float &outR) {
    if (fx < 0.0f || fy < 0.0f || fx > static_cast<float>(w - 1) || fy > static_cast<float>(h - 1)) {
        outB = outG = outR = 0.0f;
        return;
    }
    const int x0 = static_cast<int>(std::floor(fx));
    const int y0 = static_cast<int>(std::floor(fy));
    const int x1 = std::min(x0 + 1, w - 1);
    const int y1 = std::min(y0 + 1, h - 1);
    const float wx = fx - static_cast<float>(x0);
    const float wy = fy - static_cast<float>(y0);
    const float w00 = (1.0f - wx) * (1.0f - wy);
    const float w01 = wx * (1.0f - wy);
    const float w10 = (1.0f - wx) * wy;
    const float w11 = wx * wy;

    const uint8_t *p00 = bgr + (static_cast<size_t>(y0) * w + x0) * 3u;
    const uint8_t *p01 = bgr + (static_cast<size_t>(y0) * w + x1) * 3u;
    const uint8_t *p10 = bgr + (static_cast<size_t>(y1) * w + x0) * 3u;
    const uint8_t *p11 = bgr + (static_cast<size_t>(y1) * w + x1) * 3u;

    outB = w00 * p00[0] + w01 * p01[0] + w10 * p10[0] + w11 * p11[0];
    outG = w00 * p00[1] + w01 * p01[1] + w10 * p10[1] + w11 * p11[1];
    outR = w00 * p00[2] + w01 * p01[2] + w10 * p10[2] + w11 * p11[2];
}

// Align and warp BGR888 source image onto 112x112 NCHW float32 RGB [0..255]
// (exact match to OpenCV FaceRecognizerSFImpl::alignCrop + blobFromImage(..., swapRB=true)).
inline bool alignWarpBgrToSFaceRgbNchw(const uint8_t *bgr, int srcW, int srcH,
                                       const float landmarks[5][2],
                                       float outNchw[3 * kSFaceInputH * kSFaceInputW]) {
    if (!bgr || !landmarks || !outNchw || srcW < 2 || srcH < 2) return false;
    const SimilarityTransform2x3 tf = estimateSimilarityTransform5(landmarks);
    if (!tf.valid) return false;

    // Invert 2x2 linear part [a b; c d] to map dst (x,y) -> src (sx, sy)
    const double a = tf.m[0][0], b = tf.m[0][1], tx = tf.m[0][2];
    const double c = tf.m[1][0], d = tf.m[1][1], ty = tf.m[1][2];
    const double det = a * d - b * c;
    if (std::fabs(det) < 1e-12) return false;
    const double invDet = 1.0 / det;
    const double ia =  d * invDet;
    const double ib = -b * invDet;
    const double ic = -c * invDet;
    const double id =  a * invDet;

    constexpr size_t kPlane = static_cast<size_t>(kSFaceInputW) * kSFaceInputH;
    float *pR = outNchw;
    float *pG = outNchw + kPlane;
    float *pB = outNchw + kPlane * 2u;

    for (int dy = 0; dy < kSFaceInputH; ++dy) {
        const double uy = static_cast<double>(dy) - ty;
        const size_t rowOff = static_cast<size_t>(dy) * kSFaceInputW;
        for (int dx = 0; dx < kSFaceInputW; ++dx) {
            const double ux = static_cast<double>(dx) - tx;
            const float sx = static_cast<float>(ia * ux + ib * uy);
            const float sy = static_cast<float>(ic * ux + id * uy);
            float bb = 0.0f, gg = 0.0f, rr = 0.0f;
            sampleBilinearBgr(bgr, srcW, srcH, sx, sy, bb, gg, rr);
            // SFace blobFromImage has swapRB=true, scale=1.0 -> RGB in [0..255]
            pR[rowOff + dx] = rr;
            pG[rowOff + dx] = gg;
            pB[rowOff + dx] = bb;
        }
    }
    return true;
}

// -----------------------------------------------------------------------------
// MiniFASNetV2 Anti-Spoofing Preprocessing & Softmax (exact match to upstream)
// -----------------------------------------------------------------------------
inline CropRect computeMiniFasCropRect(int srcW, int srcH,
                                       float bx, float by, float bw, float bh,
                                       float scale = kMiniFasScaleV2) {
    CropRect r;
    if (srcW < 2 || srcH < 2 || bw <= 1.0f || bh <= 1.0f || scale <= 0.0f) return r;

    const float effScale = std::min(static_cast<float>(srcH - 1) / bh,
                                    std::min(static_cast<float>(srcW - 1) / bw, scale));
    const float newW = bw * effScale;
    const float newH = bh * effScale;
    const float cx = bx + bw * 0.5f;
    const float cy = by + bh * 0.5f;

    float ltx = cx - newW * 0.5f;
    float lty = cy - newH * 0.5f;
    float rbx = cx + newW * 0.5f;
    float rby = cy + newH * 0.5f;

    if (ltx < 0.0f) { rbx -= ltx; ltx = 0.0f; }
    if (lty < 0.0f) { rby -= lty; lty = 0.0f; }
    if (rbx > static_cast<float>(srcW - 1)) {
        ltx -= (rbx - static_cast<float>(srcW - 1));
        rbx = static_cast<float>(srcW - 1);
    }
    if (rby > static_cast<float>(srcH - 1)) {
        lty -= (rby - static_cast<float>(srcH - 1));
        rby = static_cast<float>(srcH - 1);
    }

    r.x1 = std::clamp(static_cast<int>(ltx), 0, srcW - 1);
    r.y1 = std::clamp(static_cast<int>(lty), 0, srcH - 1);
    r.x2 = std::clamp(static_cast<int>(rbx), r.x1, srcW - 1);
    r.y2 = std::clamp(static_cast<int>(rby), r.y1, srcH - 1);
    r.valid = (r.x2 > r.x1 && r.y2 > r.y1);
    return r;
}

// Crop and resize BGR888 into 80x80 NCHW float32 BGR [0..255] (NO /255, verified in functional.py!)
inline bool cropResizeBgrToMiniFasNchw(const uint8_t *bgr, int srcW, int srcH,
                                       const FaceBox &face,
                                       float outNchw[3 * kMiniFasInputH * kMiniFasInputW],
                                       float scale = kMiniFasScaleV2) {
    if (!bgr || !outNchw) return false;
    const CropRect cr = computeMiniFasCropRect(srcW, srcH, face.x, face.y, face.w, face.h, scale);
    if (!cr.valid) return false;

    const int cropW = cr.x2 - cr.x1 + 1;
    const int cropH = cr.y2 - cr.y1 + 1;
    constexpr size_t kPlane = static_cast<size_t>(kMiniFasInputW) * kMiniFasInputH;
    float *pB = outNchw;
    float *pG = outNchw + kPlane;
    float *pR = outNchw + kPlane * 2u;

    const float scaleX = static_cast<float>(cropW) / static_cast<float>(kMiniFasInputW);
    const float scaleY = static_cast<float>(cropH) / static_cast<float>(kMiniFasInputH);

    for (int dy = 0; dy < kMiniFasInputH; ++dy) {
        // OpenCV cv::resize(INTER_LINEAR) half-pixel center mapping
        float fy = (static_cast<float>(dy) + 0.5f) * scaleY - 0.5f;
        fy = std::clamp(fy, 0.0f, static_cast<float>(cropH - 1));
        const float sy = static_cast<float>(cr.y1) + fy;
        const size_t rowOff = static_cast<size_t>(dy) * kMiniFasInputW;
        for (int dx = 0; dx < kMiniFasInputW; ++dx) {
            float fx = (static_cast<float>(dx) + 0.5f) * scaleX - 0.5f;
            fx = std::clamp(fx, 0.0f, static_cast<float>(cropW - 1));
            const float sx = static_cast<float>(cr.x1) + fx;
            float bb = 0.0f, gg = 0.0f, rr = 0.0f;
            sampleBilinearBgr(bgr, srcW, srcH, sx, sy, bb, gg, rr);
            pB[rowOff + dx] = bb;
            pG[rowOff + dx] = gg;
            pR[rowOff + dx] = rr;
        }
    }
    return true;
}

inline LivenessResult decodeMiniFasLogits(const float logits[3]) {
    LivenessResult res;
    if (!logits) return res;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(logits[i])) return res;
    }
    const float maxL = std::max(logits[0], std::max(logits[1], logits[2]));
    const float e0 = std::exp(logits[0] - maxL);
    const float e1 = std::exp(logits[1] - maxL);
    const float e2 = std::exp(logits[2] - maxL);
    const float sum = e0 + e1 + e2;
    if (sum <= 0.0f || !std::isfinite(sum)) return res;

    res.probs[0] = e0 / sum;
    res.probs[1] = e1 / sum;
    res.probs[2] = e2 / sum;
    res.realScore = res.probs[kMiniFasRealClassIdx];
    res.labelIdx = (res.probs[1] >= res.probs[0] && res.probs[1] >= res.probs[2])
                       ? 1
                       : ((res.probs[0] >= res.probs[2]) ? 0 : 2);
    res.valid = true;
    return res;
}

// -----------------------------------------------------------------------------
// SFace 128D Embedding Normalization, Cosine Matching & Multi-Pose Templates
// -----------------------------------------------------------------------------
inline bool l2NormalizeEmbedding(const float raw[kSFaceEmbedDim], FaceEmbedding &out) {
    out = FaceEmbedding{};
    if (!raw) return false;
    double normSq = 0.0;
    for (int i = 0; i < kSFaceEmbedDim; ++i) {
        if (!std::isfinite(raw[i])) return false;
        normSq += static_cast<double>(raw[i]) * static_cast<double>(raw[i]);
    }
    if (normSq < 1e-12) return false;
    const double invNorm = 1.0 / std::sqrt(normSq);
    for (int i = 0; i < kSFaceEmbedDim; ++i) {
        out.v[i] = static_cast<float>(static_cast<double>(raw[i]) * invNorm);
    }
    out.valid = true;
    return true;
}

inline float cosineSimilarity(const FaceEmbedding &a, const FaceEmbedding &b) {
    if (!a.valid || !b.valid) return -1.0f;
    double dot = 0.0;
    for (int i = 0; i < kSFaceEmbedDim; ++i) {
        dot += static_cast<double>(a.v[i]) * static_cast<double>(b.v[i]);
    }
    return static_cast<float>(std::clamp(dot, -1.0, 1.0));
}

inline float bestTemplateSimilarity(const FaceEmbedding &probe,
                                    const std::vector<FaceEmbedding> &templates) {
    float best = -1.0f;
    for (const auto &t : templates) {
        const float s = cosineSimilarity(probe, t);
        if (s > best) best = s;
    }
    return best;
}

// -----------------------------------------------------------------------------
// Unlock Decision & Anti-Spoof Session State Machine (reusable in S2 opd-unlockd)
// -----------------------------------------------------------------------------
enum class FaceSessionVerdict : uint8_t {
    Continue = 0,
    Unlocked = 1,
    RejectedSpoof = 2,
    RejectedMismatch = 3,
    TimedOut = 4,
};

struct FaceSessionConfig {
    float    cosineThreshold    = kDefaultCosineThresh;
    float    livenessThreshold  = kDefaultLivenessThresh;
    bool     requireLiveness    = true;
    uint32_t requiredHits       = 2u;   // consecutive matching live frames required
    uint32_t maxSpoofRejects    = 3u;   // hard stop if spoof detected repeatedly
    uint32_t maxMismatchRejects = 6u;   // hard stop if wrong face shown repeatedly
    uint64_t timeoutMs          = 4000u;
};

struct FaceFrameObservation {
    uint64_t elapsedMs  = 0u;
    bool     hasFace    = false;
    float    detScore   = 0.0f;
    bool     liveValid  = false;
    int      liveLabel  = -1;
    float    liveScore  = 0.0f;
    bool     embedValid = false;
    float    cosineSim  = -1.0f;
};

class FaceAuthSession {
public:
    explicit FaceAuthSession(const FaceSessionConfig &cfg = {}) : cfg_(cfg) {}

    void reset() {
        consecutiveHits_ = 0u;
        spoofRejects_ = 0u;
        mismatchRejects_ = 0u;
        terminal_ = FaceSessionVerdict::Continue;
    }

    FaceSessionVerdict evaluate(const FaceFrameObservation &obs) {
        if (terminal_ != FaceSessionVerdict::Continue) return terminal_;
        if (obs.elapsedMs >= cfg_.timeoutMs) {
            terminal_ = FaceSessionVerdict::TimedOut;
            return terminal_;
        }
        if (!obs.hasFace) {
            consecutiveHits_ = 0u;
            return FaceSessionVerdict::Continue;
        }
        if (cfg_.requireLiveness) {
            const bool livePass = obs.liveValid &&
                                  obs.liveLabel == kMiniFasRealClassIdx &&
                                  obs.liveScore >= cfg_.livenessThreshold;
            if (!livePass) {
                consecutiveHits_ = 0u;
                spoofRejects_++;
                if (spoofRejects_ >= cfg_.maxSpoofRejects) {
                    terminal_ = FaceSessionVerdict::RejectedSpoof;
                }
                return terminal_;
            }
        }
        if (obs.embedValid && obs.cosineSim >= cfg_.cosineThreshold) {
            consecutiveHits_++;
            if (consecutiveHits_ >= std::max(1u, cfg_.requiredHits)) {
                terminal_ = FaceSessionVerdict::Unlocked;
            }
            return terminal_;
        }
        // Live face present, but identity did not match
        consecutiveHits_ = 0u;
        if (obs.embedValid) {
            mismatchRejects_++;
            if (mismatchRejects_ >= cfg_.maxMismatchRejects) {
                terminal_ = FaceSessionVerdict::RejectedMismatch;
            }
        }
        return terminal_;
    }

    uint32_t consecutiveHits() const { return consecutiveHits_; }
    uint32_t spoofRejects() const { return spoofRejects_; }
    uint32_t mismatchRejects() const { return mismatchRejects_; }

private:
    FaceSessionConfig  cfg_;
    uint32_t           consecutiveHits_ = 0u;
    uint32_t           spoofRejects_    = 0u;
    uint32_t           mismatchRejects_ = 0u;
    FaceSessionVerdict terminal_        = FaceSessionVerdict::Continue;
};

// -----------------------------------------------------------------------------
// Head Pose Estimation from 5 Landmarks & iOS Face ID-style 8-Sector Enrollment
// -----------------------------------------------------------------------------
struct HeadPoseEstimate {
    float yaw   = 0.0f; // [-1, +1]: negative = turned left, positive = turned right
    float pitch = 0.0f; // [-1, +1]: negative = tilted up,   positive = tilted down
    float rollDeg = 0.0f;
    float centerDistNorm = 0.0f; // distance of face center from frame center (normalized by min(w,h)/2)
    float faceSizeRatio  = 0.0f; // face height / frame height
    bool  valid = false;
};

// Lightweight geometric head pose estimate from YuNet's 5 landmarks:
// [0]=left-in-image eye, [1]=right-in-image eye, [2]=nose tip, [3]=left mouth, [4]=right mouth.
inline HeadPoseEstimate estimateHeadPose5(const FaceBox &face, int imgW, int imgH) {
    HeadPoseEstimate out;
    if (imgW <= 0 || imgH <= 0 || face.w <= 1.0f || face.h <= 1.0f) return out;

    const float leX = face.landmarks[0][0], leY = face.landmarks[0][1];
    const float reX = face.landmarks[1][0], reY = face.landmarks[1][1];
    const float nsX = face.landmarks[2][0], nsY = face.landmarks[2][1];
    const float lmX = face.landmarks[3][0], lmY = face.landmarks[3][1];
    const float rmX = face.landmarks[4][0], rmY = face.landmarks[4][1];

    const float eyeDx = reX - leX;
    const float eyeDy = reY - leY;
    const float eyeDist = std::hypot(eyeDx, eyeDy);
    if (eyeDist < 8.0f) return out;

    const float eyeMidX = 0.5f * (leX + reX);
    const float eyeMidY = 0.5f * (leY + reY);
    const float mouthMidX = 0.5f * (lmX + rmX);
    const float mouthMidY = 0.5f * (lmY + rmY);
    const float eyeMouthDist = std::hypot(mouthMidX - eyeMidX, mouthMidY - eyeMidY);
    if (eyeMouthDist < 8.0f) return out;

    // Roll angle of eye line in degrees
    out.rollDeg = static_cast<float>(std::atan2(eyeDy, eyeDx) * (180.0 / M_PI));

    // Yaw: nose horizontal offset relative to eye midpoint, normalized by half eye distance
    const float cosR = eyeDx / eyeDist;
    const float sinR = eyeDy / eyeDist;
    const float relNsX = (nsX - eyeMidX) * cosR + (nsY - eyeMidY) * sinR;
    const float relNsY = -(nsX - eyeMidX) * sinR + (nsY - eyeMidY) * cosR;

    out.yaw = std::clamp(relNsX / (0.5f * eyeDist), -1.0f, 1.0f);
    // Neutral nose sits around 0.45..0.52 of eye->mouth vertical distance; shift around 0.48
    const float pitchNorm = (relNsY / eyeMouthDist) - 0.48f;
    out.pitch = std::clamp(pitchNorm * 3.0f, -1.0f, 1.0f);

    const float fcx = face.x + face.w * 0.5f;
    const float fcy = face.y + face.h * 0.5f;
    const float halfMin = 0.5f * static_cast<float>(std::min(imgW, imgH));
    out.centerDistNorm = std::hypot(fcx - 0.5f * imgW, fcy - 0.5f * imgH) / std::max(1.0f, halfMin);
    out.faceSizeRatio = face.h / static_cast<float>(imgH);
    out.valid = true;
    return out;
}

// Classify yaw/pitch into iOS Face ID-style 8 directional ring sectors (0..7) or center (-1).
// Sector 0 = right (0 deg), counter-clockwise every 45 deg: 0:R, 1:UR, 2:U, 3:UL, 4:L, 5:DL, 6:D, 7:DR.
inline int classifyPoseRingSector(float yaw, float pitch, float minTiltRadius = 0.16f) {
    const float r = std::hypot(yaw, pitch);
    if (r < minTiltRadius) return -1; // neutral frontal center
    // Note: pitch < 0 means looking UP, so invert pitch for standard screen math (+y up)
    double angleDeg = std::atan2(-static_cast<double>(pitch), static_cast<double>(yaw)) * (180.0 / M_PI);
    if (angleDeg < 0.0) angleDeg += 360.0;
    const int sector = static_cast<int>(std::floor((angleDeg + 22.5) / 45.0)) % 8;
    return sector;
}

// -----------------------------------------------------------------------------
// Sleep/Wake Low-Power Trigger Policy (Zero Background Polling / Zero Pocket Burn)
// -----------------------------------------------------------------------------
// Guarantees:
//   - At most ONE automatic face scan per hardware display wake epoch (hw.epoch).
//   - NEVER starts camera while hw.screenOff == true.
//   - On immediate desktop->lockscreen transition (power button lock while screen is still
//     shutting off), waits a brief grace window (default 350ms) so power-button sleep causes
//     ZERO camera power-ups; on true wake from sleep (screenOff 1 -> 0), triggers immediately (0ms).
//   - Immediately requests abort if hw.screenOff transitions to true mid-scan.
struct FaceWakePolicyConfig {
    uint64_t initialLockGraceMs = 350u; // wait before auto-scan if invoked while screen already on
    uint64_t manualRetryCooldownMs = 600u;
};

enum class FaceWakeAction : uint8_t {
    Idle = 0,
    StartAutoScan = 1,
    AbortActiveScan = 2,
};

struct FaceWakeObservation {
    uint64_t nowMs           = 0u;
    bool     hwValid         = false;
    bool     screenOff       = false;
    uint64_t hwEpoch         = 0u;
    bool     faceReady       = false; // enrolled + enabled + RAM session key available
    bool     scanInProgress  = false;
};

class FaceWakePolicy {
public:
    explicit FaceWakePolicy(const FaceWakePolicyConfig &cfg = {}) : cfg_(cfg) {}

    void onLockScreenInvoked(uint64_t nowMs, bool hwValid, bool screenOff, uint64_t hwEpoch) {
        invokeMs_ = nowMs;
        lastScreenOff_ = hwValid ? screenOff : false;
        hasSeenEpoch_ = hwValid;
        lastEpoch_ = hwEpoch;
        scannedThisEpoch_ = false;
        wokeFromSleep_ = false;
        // If invoked while display is already off, wait for real wake edge (screenOff 1->0)
        if (hwValid && screenOff) {
            scannedThisEpoch_ = true;
        }
    }

    void onScreenSleep() {
        lastScreenOff_ = true;
        scannedThisEpoch_ = true;
    }

    FaceWakeAction evaluate(const FaceWakeObservation &obs) {
        // Always track hardware sleep/wake transitions even while !faceReady so
        // late readiness does not lose edge awareness.
        if (obs.hwValid && obs.screenOff) {
            lastScreenOff_ = true;
            if (hasSeenEpoch_ && obs.hwEpoch != lastEpoch_) {
                lastEpoch_ = obs.hwEpoch;
            }
            scannedThisEpoch_ = true; // never scan while off
            return obs.scanInProgress ? FaceWakeAction::AbortActiveScan : FaceWakeAction::Idle;
        }

        // Detect real display wake transition (screenOff 1->0 OR hw.epoch advanced while screen on)
        if (obs.hwValid && !obs.screenOff) {
            const bool epochAdvanced = hasSeenEpoch_ && (obs.hwEpoch != lastEpoch_);
            if (lastScreenOff_ || epochAdvanced) {
                lastScreenOff_ = false;
                lastEpoch_ = obs.hwEpoch;
                hasSeenEpoch_ = true;
                scannedThisEpoch_ = false;
                wokeFromSleep_ = true;
            } else if (!hasSeenEpoch_) {
                hasSeenEpoch_ = true;
                lastEpoch_ = obs.hwEpoch;
            }
        } else if (!obs.hwValid && lastScreenOff_ && !obs.screenOff) {
            // Fallback when hardware idle-display sysctl is unavailable: NSWorkspaceScreensDidWake
            // clears the prior onScreenSleep() gate so face unlock can re-arm once.
            lastScreenOff_ = false;
            scannedThisEpoch_ = false;
            wokeFromSleep_ = true;
        }

        if (!obs.faceReady) {
            return obs.scanInProgress ? FaceWakeAction::AbortActiveScan : FaceWakeAction::Idle;
        }

        if (obs.scanInProgress || scannedThisEpoch_) {
            return FaceWakeAction::Idle;
        }

        // If woke from sleep, scan immediately with 0ms delay.
        // If freshly entered lockscreen while screen was already on (e.g. power-key lock),
        // enforce initialLockGraceMs so a lock-then-sleep power press triggers 0 camera wakeups.
        if (!wokeFromSleep_ && obs.nowMs < invokeMs_ + cfg_.initialLockGraceMs) {
            return FaceWakeAction::Idle;
        }

        scannedThisEpoch_ = true;
        return FaceWakeAction::StartAutoScan;
    }

    bool canManualRetry(uint64_t nowMs, bool screenOff, bool faceReady, bool scanInProgress) {
        if (!faceReady || screenOff || scanInProgress) return false;
        if (lastManualRetryMs_ != 0u && nowMs < lastManualRetryMs_ + cfg_.manualRetryCooldownMs) {
            return false;
        }
        lastManualRetryMs_ = nowMs;
        return true;
    }

    bool scannedThisEpoch() const { return scannedThisEpoch_; }

private:
    FaceWakePolicyConfig cfg_;
    uint64_t invokeMs_          = 0u;
    uint64_t lastEpoch_         = 0u;
    uint64_t lastManualRetryMs_ = 0u;
    bool     hasSeenEpoch_      = false;
    bool     lastScreenOff_     = false;
    bool     scannedThisEpoch_  = false;
    bool     wokeFromSleep_     = false;
};

// -----------------------------------------------------------------------------
// Simple Binary Template File I/O (S1 bench only; S2 encrypts inside vault)
// -----------------------------------------------------------------------------
constexpr uint32_t kTemplateMagic   = 0x4f464143u; // "OFAC"
constexpr uint32_t kTemplateVersion = 1u;

inline bool saveTemplatesFile(const std::string &path, const std::vector<FaceEmbedding> &templates) {
    if (templates.empty()) return false;
    FILE *fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    const uint32_t hdr[4] = {
        kTemplateMagic, kTemplateVersion,
        static_cast<uint32_t>(templates.size()), static_cast<uint32_t>(kSFaceEmbedDim)
    };
    bool ok = (std::fwrite(hdr, sizeof(hdr), 1, fp) == 1);
    for (const auto &t : templates) {
        if (!t.valid || std::fwrite(t.v.data(), sizeof(float), kSFaceEmbedDim, fp) != kSFaceEmbedDim) {
            ok = false;
            break;
        }
    }
    std::fclose(fp);
    return ok;
}

inline bool loadTemplatesFile(const std::string &path, std::vector<FaceEmbedding> &out) {
    out.clear();
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    uint32_t hdr[4] = {};
    if (std::fread(hdr, sizeof(hdr), 1, fp) != 1 ||
        hdr[0] != kTemplateMagic || hdr[1] != kTemplateVersion ||
        hdr[2] == 0u || hdr[2] > 64u || hdr[3] != static_cast<uint32_t>(kSFaceEmbedDim)) {
        std::fclose(fp);
        return false;
    }
    out.resize(hdr[2]);
    for (uint32_t i = 0; i < hdr[2]; ++i) {
        float raw[kSFaceEmbedDim] = {};
        if (std::fread(raw, sizeof(float), kSFaceEmbedDim, fp) != kSFaceEmbedDim ||
            !l2NormalizeEmbedding(raw, out[i])) {
            out.clear();
            std::fclose(fp);
            return false;
        }
    }
    std::fclose(fp);
    return true;
}

// Write BGR888 image as binary PPM (P6, RGB order) for visual inspection without deps
inline bool writeBgrAsPpm(const std::string &path, const uint8_t *bgr, int w, int h) {
    if (!bgr || w <= 0 || h <= 0) return false;
    FILE *fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    std::vector<uint8_t> row(static_cast<size_t>(w) * 3u);
    for (int y = 0; y < h; ++y) {
        const uint8_t *src = bgr + static_cast<size_t>(y) * w * 3u;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = src[x * 3 + 2]; // R
            row[x * 3 + 1] = src[x * 3 + 1]; // G
            row[x * 3 + 2] = src[x * 3 + 0]; // B
        }
        if (std::fwrite(row.data(), 1, row.size(), fp) != row.size()) {
            std::fclose(fp);
            return false;
        }
    }
    std::fclose(fp);
    return true;
}

} // namespace opd_face
