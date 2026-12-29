// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): MNN 2.9.2 CPU inference engine for YuNet + MiniFASNetV2 + SFace.

#include "OPDFaceEngine.h"

#include <MNN/Interpreter.hpp>
#include <MNN/Tensor.hpp>

#include <chrono>
#include <cstring>

namespace opd_face {

namespace {

using SteadyClock = std::chrono::steady_clock;

double elapsedMsSince(SteadyClock::time_point t0) {
    return std::chrono::duration<double, std::milli>(SteadyClock::now() - t0).count();
}

struct MnnModel {
    MNN::Interpreter *net     = nullptr;
    MNN::Session     *session = nullptr;
    MNN::Tensor      *input   = nullptr;

    ~MnnModel() { reset(); }

    void reset() {
        if (net && session) {
            net->releaseSession(session);
        }
        session = nullptr;
        input = nullptr;
        if (net) {
            delete net;
            net = nullptr;
        }
    }

    bool load(const std::string &path, int numThreads, bool lowPrecision,
              const char *inputName, const std::vector<int> &fixedShape, std::string *errOut) {
        reset();
        net = MNN::Interpreter::createFromFile(path.c_str());
        if (!net) {
            if (errOut) *errOut = "MNN failed to load model: " + path;
            return false;
        }
        MNN::ScheduleConfig sc;
        sc.type = MNN_FORWARD_CPU;
        sc.numThread = (numThreads > 0) ? numThreads : 4;
        MNN::BackendConfig bc;
        bc.precision = lowPrecision ? MNN::BackendConfig::Precision_Low
                                    : MNN::BackendConfig::Precision_Normal;
        // MUST use Power_Normal (NOT Power_High): MNN CPUBackend calls ThreadPool::active()
        // permanently under Power_High, spin-yielding 3 worker cores at ~300% CPU between frames.
        // Power_Normal activates threads only during runSession() and sleeps on condvar when idle.
        bc.power = MNN::BackendConfig::Power_Normal;
        sc.backendConfig = &bc;

        session = net->createSession(sc);
        if (!session) {
            if (errOut) *errOut = "MNN failed to create session: " + path;
            reset();
            return false;
        }
        input = net->getSessionInput(session, inputName);
        if (!input) {
            input = net->getSessionInput(session, nullptr);
        }
        if (!input) {
            if (errOut) *errOut = "MNN failed to resolve input tensor: " + path;
            reset();
            return false;
        }
        if (!fixedShape.empty()) {
            net->resizeTensor(input, fixedShape);
            net->resizeSession(session);
        }
        return true;
    }
};

} // namespace

struct OPDFaceEngine::Impl {
    FaceEngineConfig cfg;
    MnnModel         yunet;
    MnnModel         liveness;
    MnnModel         sface;
    int              detPadW = 0;
    int              detPadH = 0;
    bool             ready   = false;
    bool             hasLive = false;

    std::vector<float> detInputBuf;
    std::vector<float> liveInputBuf;
    std::vector<float> sfaceInputBuf;
};

OPDFaceEngine::OPDFaceEngine() : impl_(std::make_unique<Impl>()) {}
OPDFaceEngine::~OPDFaceEngine() = default;

bool OPDFaceEngine::init(const FaceEngineConfig &cfg, std::string *errOut) {
    impl_->ready = false;
    impl_->hasLive = false;
    impl_->yunet.reset();
    impl_->liveness.reset();
    impl_->sface.reset();
    impl_->cfg = cfg;
    impl_->detPadW = 0;
    impl_->detPadH = 0;

    auto cleanupOnFail = [&]() {
        impl_->yunet.reset();
        impl_->liveness.reset();
        impl_->sface.reset();
        impl_->ready = false;
        impl_->hasLive = false;
        return false;
    };

    if (!impl_->yunet.load(cfg.yunetPath, cfg.numThreads, cfg.lowPrecision,
                           "input", {1, 3, 256, 320}, errOut)) {
        return cleanupOnFail();
    }
    impl_->detPadW = 320;
    impl_->detPadH = 256;

    if (!impl_->sface.load(cfg.sfacePath, cfg.numThreads, cfg.lowPrecision,
                           "data", {1, 3, kSFaceInputH, kSFaceInputW}, errOut)) {
        return cleanupOnFail();
    }
    if (!cfg.livenessPath.empty()) {
        if (!impl_->liveness.load(cfg.livenessPath, cfg.numThreads, cfg.lowPrecision,
                                  "input", {1, 3, kMiniFasInputH, kMiniFasInputW}, errOut)) {
            return cleanupOnFail();
        }
        impl_->hasLive = true;
    }

    impl_->liveInputBuf.resize(3u * kMiniFasInputH * kMiniFasInputW);
    impl_->sfaceInputBuf.resize(3u * kSFaceInputH * kSFaceInputW);
    impl_->ready = true;
    return true;
}

bool OPDFaceEngine::isReady() const { return impl_->ready; }
bool OPDFaceEngine::hasLiveness() const { return impl_->hasLive; }

bool OPDFaceEngine::detect(const uint8_t *bgr, int w, int h,
                           std::vector<FaceBox> &outFaces, double *outMs) {
    outFaces.clear();
    if (!impl_->ready || !bgr || w <= 0 || h <= 0) return false;
    const auto t0 = SteadyClock::now();

    const int padW = yunetPaddedDim(w);
    const int padH = yunetPaddedDim(h);
    if (padW != impl_->detPadW || padH != impl_->detPadH) {
        impl_->yunet.net->resizeTensor(impl_->yunet.input, {1, 3, padH, padW});
        impl_->yunet.net->resizeSession(impl_->yunet.session);
        impl_->detPadW = padW;
        impl_->detPadH = padH;
    }

    const size_t needElems = 3u * static_cast<size_t>(padW) * static_cast<size_t>(padH);
    if (impl_->detInputBuf.size() < needElems) impl_->detInputBuf.resize(needElems);
    if (!packBgrToYuNetNchw(bgr, w, h, padW, padH, impl_->detInputBuf.data())) return false;

    MNN::Tensor hostIn(impl_->yunet.input, MNN::Tensor::CAFFE);
    if (static_cast<size_t>(hostIn.elementSize()) != needElems) return false;
    std::memcpy(hostIn.host<float>(), impl_->detInputBuf.data(), needElems * sizeof(float));
    impl_->yunet.input->copyFromHostTensor(&hostIn);

    if (impl_->yunet.net->runSession(impl_->yunet.session) != MNN::NO_ERROR) return false;

    static constexpr const char *kClsNames[3]  = { "cls_8",  "cls_16",  "cls_32"  };
    static constexpr const char *kObjNames[3]  = { "obj_8",  "obj_16",  "obj_32"  };
    static constexpr const char *kBboxNames[3] = { "bbox_8", "bbox_16", "bbox_32" };
    static constexpr const char *kKpsNames[3]  = { "kps_8",  "kps_16",  "kps_32"  };
    static constexpr int         kStrides[3]   = { 8, 16, 32 };

    std::vector<float> clsBuf[3], objBuf[3], bboxBuf[3], kpsBuf[3];
    YuNetScaleOutputs scales[3];
    auto fetchOut = [&](const char *name, std::vector<float> &dst) -> bool {
        MNN::Tensor *t = impl_->yunet.net->getSessionOutput(impl_->yunet.session, name);
        if (!t) return false;
        MNN::Tensor hostT(t, MNN::Tensor::CAFFE);
        t->copyToHostTensor(&hostT);
        const int n = hostT.elementSize();
        if (n <= 0) return false;
        dst.resize(static_cast<size_t>(n));
        std::memcpy(dst.data(), hostT.host<float>(), static_cast<size_t>(n) * sizeof(float));
        return true;
    };

    for (int s = 0; s < 3; ++s) {
        const size_t cells = static_cast<size_t>(padW / kStrides[s]) * static_cast<size_t>(padH / kStrides[s]);
        if (!fetchOut(kClsNames[s], clsBuf[s]) || clsBuf[s].size() < cells ||
            !fetchOut(kObjNames[s], objBuf[s]) || objBuf[s].size() < cells ||
            !fetchOut(kBboxNames[s], bboxBuf[s]) || bboxBuf[s].size() < cells * 4u ||
            !fetchOut(kKpsNames[s], kpsBuf[s]) || kpsBuf[s].size() < cells * 10u) {
            return false;
        }
        scales[s].stride = kStrides[s];
        scales[s].cls    = clsBuf[s].data();
        scales[s].obj    = objBuf[s].data();
        scales[s].bbox   = bboxBuf[s].data();
        scales[s].kps    = kpsBuf[s].data();
    }

    outFaces = decodeYuNetOutputs(scales, padW, padH,
                                  impl_->cfg.detScoreThresh, impl_->cfg.detNmsThresh, 50);
    if (outMs) *outMs = elapsedMsSince(t0);
    return true;
}

bool OPDFaceEngine::checkLiveness(const uint8_t *bgr, int w, int h,
                                  const FaceBox &face, LivenessResult &outLive, double *outMs) {
    outLive = LivenessResult{};
    if (!impl_->ready || !impl_->hasLive || !bgr) return false;
    const auto t0 = SteadyClock::now();

    if (!cropResizeBgrToMiniFasNchw(bgr, w, h, face, impl_->liveInputBuf.data(), kMiniFasScaleV2)) {
        return false;
    }

    MNN::Tensor hostIn(impl_->liveness.input, MNN::Tensor::CAFFE);
    const size_t nBytes = impl_->liveInputBuf.size() * sizeof(float);
    if (static_cast<size_t>(hostIn.size()) < nBytes) return false;
    std::memcpy(hostIn.host<float>(), impl_->liveInputBuf.data(), nBytes);
    impl_->liveness.input->copyFromHostTensor(&hostIn);

    if (impl_->liveness.net->runSession(impl_->liveness.session) != MNN::NO_ERROR) return false;

    MNN::Tensor *outT = impl_->liveness.net->getSessionOutput(impl_->liveness.session, "output");
    if (!outT) outT = impl_->liveness.net->getSessionOutput(impl_->liveness.session, nullptr);
    if (!outT) return false;

    MNN::Tensor hostOut(outT, MNN::Tensor::CAFFE);
    outT->copyToHostTensor(&hostOut);
    if (hostOut.elementSize() < 3) return false;

    outLive = decodeMiniFasLogits(hostOut.host<float>());
    if (outMs) *outMs = elapsedMsSince(t0);
    return outLive.valid;
}

bool OPDFaceEngine::extractEmbedding(const uint8_t *bgr, int w, int h,
                                     const FaceBox &face, FaceEmbedding &outEmbed,
                                     double *outAlignMs, double *outEmbedMs) {
    outEmbed = FaceEmbedding{};
    if (!impl_->ready || !bgr) return false;

    const auto tAlign0 = SteadyClock::now();
    if (!alignWarpBgrToSFaceRgbNchw(bgr, w, h, face.landmarks, impl_->sfaceInputBuf.data())) {
        return false;
    }
    if (outAlignMs) *outAlignMs = elapsedMsSince(tAlign0);

    const auto tEmbed0 = SteadyClock::now();
    MNN::Tensor hostIn(impl_->sface.input, MNN::Tensor::CAFFE);
    const size_t nBytes = impl_->sfaceInputBuf.size() * sizeof(float);
    if (static_cast<size_t>(hostIn.size()) < nBytes) return false;
    std::memcpy(hostIn.host<float>(), impl_->sfaceInputBuf.data(), nBytes);
    impl_->sface.input->copyFromHostTensor(&hostIn);

    if (impl_->sface.net->runSession(impl_->sface.session) != MNN::NO_ERROR) return false;

    MNN::Tensor *outT = impl_->sface.net->getSessionOutput(impl_->sface.session, "fc1");
    if (!outT) outT = impl_->sface.net->getSessionOutput(impl_->sface.session, nullptr);
    if (!outT) return false;

    MNN::Tensor hostOut(outT, MNN::Tensor::CAFFE);
    outT->copyToHostTensor(&hostOut);
    if (hostOut.elementSize() < kSFaceEmbedDim) return false;

    const bool ok = l2NormalizeEmbedding(hostOut.host<float>(), outEmbed);
    if (outEmbedMs) *outEmbedMs = elapsedMsSince(tEmbed0);
    return ok;
}

bool OPDFaceEngine::analyze(const uint8_t *bgr, int w, int h,
                            FaceAnalysisResult &out,
                            bool runLiveness,
                            bool runEmbedding,
                            float minFacePx) {
    out = FaceAnalysisResult{};
    if (!detect(bgr, w, h, out.faces, &out.timings.detMs)) return false;
    out.primaryIdx = selectPrimaryFace(out.faces, minFacePx);
    if (out.primaryIdx < 0) return true;

    const FaceBox &primary = out.faces[static_cast<size_t>(out.primaryIdx)];
    if (runLiveness && impl_->hasLive) {
        (void)checkLiveness(bgr, w, h, primary, out.liveness, &out.timings.livenessMs);
    }
    if (runEmbedding) {
        (void)extractEmbedding(bgr, w, h, primary, out.embedding,
                               &out.timings.alignMs, &out.timings.embedMs);
    }
    return true;
}

} // namespace opd_face
