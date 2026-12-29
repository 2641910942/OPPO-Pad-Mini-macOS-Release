// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): MNN 2.9.2 CPU inference engine for YuNet + MiniFASNetV2 + SFace.

#pragma once

#include "OPDFaceCore.h"

#include <memory>
#include <string>
#include <vector>

namespace opd_face {

struct FaceEngineConfig {
    std::string yunetPath;
    std::string livenessPath; // optional; if empty liveness is skipped
    std::string sfacePath;
    int         numThreads   = 4;
    bool        lowPrecision = false;
    float       detScoreThresh = kDefaultDetScoreThresh;
    float       detNmsThresh   = kDefaultDetNmsThresh;
};

struct FacePipelineTimings {
    double detMs      = 0.0;
    double livenessMs = 0.0;
    double alignMs    = 0.0;
    double embedMs    = 0.0;
    double totalMs() const { return detMs + livenessMs + alignMs + embedMs; }
};

struct FaceAnalysisResult {
    std::vector<FaceBox> faces;
    int                  primaryIdx = -1;
    LivenessResult       liveness;
    FaceEmbedding        embedding;
    FacePipelineTimings  timings;
};

class OPDFaceEngine {
public:
    OPDFaceEngine();
    ~OPDFaceEngine();

    OPDFaceEngine(const OPDFaceEngine &) = delete;
    OPDFaceEngine &operator=(const OPDFaceEngine &) = delete;

    bool init(const FaceEngineConfig &cfg, std::string *errOut = nullptr);
    bool isReady() const;
    bool hasLiveness() const;

    // Run YuNet face detection on BGR888 image (w x h).
    bool detect(const uint8_t *bgr, int w, int h,
                std::vector<FaceBox> &outFaces, double *outMs = nullptr);

    // Run MiniFASNetV2 anti-spoofing on BGR888 image for one detected face.
    bool checkLiveness(const uint8_t *bgr, int w, int h,
                       const FaceBox &face, LivenessResult &outLive, double *outMs = nullptr);

    // Run 5-point ArcFace alignment + SFace 128D embedding extraction.
    bool extractEmbedding(const uint8_t *bgr, int w, int h,
                          const FaceBox &face, FaceEmbedding &outEmbed,
                          double *outAlignMs = nullptr, double *outEmbedMs = nullptr);

    // Run full pipeline (detect -> primary face -> liveness -> embedding).
    bool analyze(const uint8_t *bgr, int w, int h,
                 FaceAnalysisResult &out,
                 bool runLiveness = true,
                 bool runEmbedding = true,
                 float minFacePx = 40.0f);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace opd_face
