// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-face-bench — S1 Prototype & Benchmark CLI for Face Unlock on OPPO Pad Mini (OPD2515).
//
// Modes:
//   --models <dir> --image <img.jpg|png>              Offline image detection + liveness + embedding
//   --models <dir> --compare <img1> <img2>            Compare two face images (cosine similarity)
//   --models <dir> --bench-cam [N] [--save <p.ppm>]   Live camera benchmark via AVFoundation (OPDCamera)
//   --models <dir> --enroll <tpl.bin> [--samples 5]   Enroll live camera templates (no raw photos saved)
//   --models <dir> --verify <tpl.bin> [--timeout-ms]  End-to-end simulated unlock timing benchmark

#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <mach/mach.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "OPDFaceEngine.h"

using namespace opd_face;

namespace {

using SteadyClock = std::chrono::steady_clock;

double elapsedMs(SteadyClock::time_point t0) {
    return std::chrono::duration<double, std::milli>(SteadyClock::now() - t0).count();
}

double currentRssMb() {
    mach_task_basic_info_data_t info = {};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0.0;
    }
    return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
}

// Decode any macOS ImageIO-supported image (JPEG/PNG/HEIC/TIFF) into BGR888,
// optionally downscaling so the longer edge <= maxEdge (preserving aspect ratio).
bool loadImageAsBgr(const std::string &path, int maxEdge,
                    std::vector<uint8_t> &outBgr, int &outW, int &outH) {
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
        if (!src) return false;

        CGImageRef img = nullptr;
        if (maxEdge > 0) {
            NSDictionary *opts = @{
                (id)kCGImageSourceCreateThumbnailFromImageAlways : @YES,
                (id)kCGImageSourceCreateThumbnailWithTransform   : @YES,
                (id)kCGImageSourceThumbnailMaxPixelSize          : @(maxEdge),
            };
            img = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
        } else {
            img = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
        }
        CFRelease(src);
        if (!img) return false;

        const size_t w = CGImageGetWidth(img);
        const size_t h = CGImageGetHeight(img);
        if (w < 4 || h < 4 || w > 4096 || h > 4096) {
            CGImageRelease(img);
            return false;
        }

        std::vector<uint8_t> rgba(w * h * 4u, 0u);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(
            rgba.data(), w, h, 8, w * 4u, cs,
            static_cast<uint32_t>(kCGImageAlphaPremultipliedLast) |
            static_cast<uint32_t>(kCGBitmapByteOrder32Big));
        CGColorSpaceRelease(cs);
        if (!ctx) {
            CGImageRelease(img);
            return false;
        }
        CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), img);
        CGContextRelease(ctx);
        CGImageRelease(img);

        outW = static_cast<int>(w);
        outH = static_cast<int>(h);
        outBgr.resize(w * h * 3u);
        for (size_t i = 0; i < w * h; ++i) {
            outBgr[i * 3u + 0u] = rgba[i * 4u + 2u]; // B
            outBgr[i * 3u + 1u] = rgba[i * 4u + 1u]; // G
            outBgr[i * 3u + 2u] = rgba[i * 4u + 0u]; // R
        }
        return true;
    }
}

// Fast bilinear downscale from BGRA32 CVPixelBuffer -> BGR888 with long edge <= maxEdge.
void downscaleBgraToBgr(const uint8_t *bgra, int srcW, int srcH, size_t srcStride,
                        int maxEdge, std::vector<uint8_t> &outBgr, int &outW, int &outH,
                        uint32_t &outLumaMean) {
    int dstW = srcW;
    int dstH = srcH;
    const int longSide = std::max(srcW, srcH);
    if (maxEdge > 0 && longSide > maxEdge) {
        const double s = static_cast<double>(maxEdge) / static_cast<double>(longSide);
        dstW = std::max(16, static_cast<int>(std::lround(srcW * s)));
        dstH = std::max(16, static_cast<int>(std::lround(srcH * s)));
    }
    outW = dstW;
    outH = dstH;
    outBgr.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 3u);

    std::vector<int> mapX(static_cast<size_t>(dstW));
    for (int x = 0; x < dstW; ++x) {
        int sx = static_cast<int>((static_cast<int64_t>(x) * srcW) / dstW);
        mapX[static_cast<size_t>(x)] = std::clamp(sx, 0, srcW - 1);
    }

    uint64_t lumaSum = 0ULL;
    uint64_t lumaCnt = 0ULL;
    for (int y = 0; y < dstH; ++y) {
        int sy = static_cast<int>((static_cast<int64_t>(y) * srcH) / dstH);
        sy = std::clamp(sy, 0, srcH - 1);
        const uint8_t *srcRow = bgra + static_cast<size_t>(sy) * srcStride;
        uint8_t *dstRow = outBgr.data() + static_cast<size_t>(y) * dstW * 3u;
        const bool sampleY = ((y & 3) == 0);
        for (int x = 0; x < dstW; ++x) {
            const uint8_t *px = srcRow + static_cast<size_t>(mapX[static_cast<size_t>(x)]) * 4u;
            dstRow[x * 3 + 0] = px[0]; // B
            dstRow[x * 3 + 1] = px[1]; // G
            dstRow[x * 3 + 2] = px[2]; // R
            if (sampleY && ((x & 3) == 0)) {
                lumaSum += (static_cast<uint64_t>(px[2]) * 77ULL +
                            static_cast<uint64_t>(px[1]) * 150ULL +
                            static_cast<uint64_t>(px[0]) * 29ULL) >> 8;
                lumaCnt++;
            }
        }
    }
    outLumaMean = lumaCnt ? static_cast<uint32_t>(lumaSum / lumaCnt) : 0u;
}

void printUsage(const char *argv0) {
    std::fprintf(stderr,
        "Usage: %s --models <dir> [options] <mode>\n"
        "Options:\n"
        "  --threads <N>          MNN CPU threads (default 4)\n"
        "  --low-prec             Use MNN Precision_Low\n"
        "  --det-edge <px>        Long edge for detection input (default 320)\n"
        "  --no-liveness          Disable MiniFASNetV2 liveness model\n"
        "  --cosine-thresh <f>    Cosine threshold (default %.2f)\n"
        "  --live-thresh <f>      Liveness threshold (default %.2f)\n"
        "  --timeout-ms <ms>      Verify/enroll timeout ms (default 4500)\n"
        "  --save <file.ppm>      Save first captured upright frame as PPM\n"
        "  --list-cams            List AVFoundation video capture devices\n"
        "Modes:\n"
        "  --image <path>         Analyze a single image file\n"
        "  --compare <p1> <p2>    Compare two face images\n"
        "  --bench-cam [N]        Benchmark N frames from front camera (default 15)\n"
        "  --enroll <tpl.bin> [K] Enroll K live face templates (default 5)\n"
        "  --verify <tpl.bin>     Simulate end-to-end face unlock against enrolled template\n",
        argv0, kDefaultCosineThresh, kDefaultLivenessThresh);
}

int runImageMode(OPDFaceEngine &eng, const std::string &path, int maxEdge, bool runLive) {
    std::vector<uint8_t> bgr;
    int w = 0, h = 0;
    if (!loadImageAsBgr(path, maxEdge, bgr, w, h)) {
        std::fprintf(stderr, "FAIL: cannot decode image %s\n", path.c_str());
        return 1;
    }
    FaceAnalysisResult r;
    if (!eng.analyze(bgr.data(), w, h, r, runLive, true, 24.0f)) {
        std::fprintf(stderr, "FAIL: engine analyze failed\n");
        return 1;
    }
    std::printf("IMAGE %s (%dx%d) faces=%zu primary=%d | det=%.2fms live=%.2fms align=%.2fms embed=%.2fms total=%.2fms rss=%.1fMB\n",
                path.c_str(), w, h, r.faces.size(), r.primaryIdx,
                r.timings.detMs, r.timings.livenessMs, r.timings.alignMs, r.timings.embedMs,
                r.timings.totalMs(), currentRssMb());
    if (r.primaryIdx >= 0) {
        const auto &f = r.faces[static_cast<size_t>(r.primaryIdx)];
        std::printf("  PRIMARY bbox=(%.1f,%.1f %.1fx%.1f) detScore=%.3f\n", f.x, f.y, f.w, f.h, f.score);
        if (r.liveness.valid) {
            std::printf("  LIVENESS label=%d(%s) realScore=%.4f probs=[%.3f, %.3f, %.3f]\n",
                        r.liveness.labelIdx, (r.liveness.labelIdx == 1 ? "REAL" : "SPOOF"),
                        r.liveness.realScore, r.liveness.probs[0], r.liveness.probs[1], r.liveness.probs[2]);
        }
        if (r.embedding.valid) {
            std::printf("  EMBEDDING valid=1 first4=[%.4f, %.4f, %.4f, %.4f]\n",
                        r.embedding.v[0], r.embedding.v[1], r.embedding.v[2], r.embedding.v[3]);
        }
    }
    return 0;
}

int runCompareMode(OPDFaceEngine &eng, const std::string &p1, const std::string &p2,
                   int maxEdge, bool runLive, float cosThresh) {
    std::vector<uint8_t> b1, b2;
    int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
    if (!loadImageAsBgr(p1, maxEdge, b1, w1, h1) || !loadImageAsBgr(p2, maxEdge, b2, w2, h2)) {
        std::fprintf(stderr, "FAIL: cannot decode compare images\n");
        return 1;
    }
    FaceAnalysisResult r1, r2;
    eng.analyze(b1.data(), w1, h1, r1, runLive, true, 24.0f);
    eng.analyze(b2.data(), w2, h2, r2, runLive, true, 24.0f);
    const float sim = cosineSimilarity(r1.embedding, r2.embedding);
    std::printf("COMPARE:\n"
                "  img1=%s (%dx%d) faces=%zu det=%.2fms live=%.3f(%s) embed=%d\n"
                "  img2=%s (%dx%d) faces=%zu det=%.2fms live=%.3f(%s) embed=%d\n"
                "  cosine_similarity=%.4f (thresh=%.2f -> %s)\n",
                p1.c_str(), w1, h1, r1.faces.size(), r1.timings.detMs,
                r1.liveness.realScore, r1.liveness.labelIdx == 1 ? "REAL" : "FAKE", r1.embedding.valid ? 1 : 0,
                p2.c_str(), w2, h2, r2.faces.size(), r2.timings.detMs,
                r2.liveness.realScore, r2.liveness.labelIdx == 1 ? "REAL" : "FAKE", r2.embedding.valid ? 1 : 0,
                sim, cosThresh, (sim >= cosThresh ? "SAME_PERSON" : "DIFFERENT"));
    return (r1.embedding.valid && r2.embedding.valid) ? 0 : 2;
}

struct CapturedFrame {
    std::vector<uint8_t> bgr;
    int      w        = 0;
    int      h        = 0;
    int      srcW     = 0;
    int      srcH     = 0;
    uint32_t lumaMean = 0u;
    double   prepMs   = 0.0;
    uint64_t seq      = 0ULL;
};

struct FrameMailbox {
    std::mutex              mu;
    std::condition_variable cv;
    CapturedFrame           latest;
    uint64_t                seq = 0ULL;
    int                     detEdge = 320;
};

} // namespace

@interface OPDFaceAvDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property (nonatomic, assign) FrameMailbox *mailbox;
@end

@implementation OPDFaceAvDelegate
- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection *)connection {
    (void)output; (void)connection;
    if (!self.mailbox) return;
    CVImageBufferRef imgBuf = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!imgBuf) return;

    const auto t0 = SteadyClock::now();
    CVPixelBufferLockBaseAddress(imgBuf, kCVPixelBufferLock_ReadOnly);
    const int srcW = static_cast<int>(CVPixelBufferGetWidth(imgBuf));
    const int srcH = static_cast<int>(CVPixelBufferGetHeight(imgBuf));
    const size_t stride = CVPixelBufferGetBytesPerRow(imgBuf);
    const uint8_t *base = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(imgBuf));

    CapturedFrame cf;
    if (base && srcW >= 4 && srcH >= 4) {
        cf.srcW = srcW;
        cf.srcH = srcH;
        downscaleBgraToBgr(base, srcW, srcH, stride, self.mailbox->detEdge,
                           cf.bgr, cf.w, cf.h, cf.lumaMean);
        cf.prepMs = elapsedMs(t0);
    }
    CVPixelBufferUnlockBaseAddress(imgBuf, kCVPixelBufferLock_ReadOnly);

    if (cf.bgr.empty()) return;
    {
        std::lock_guard<std::mutex> lk(self.mailbox->mu);
        self.mailbox->seq++;
        cf.seq = self.mailbox->seq;
        self.mailbox->latest = std::move(cf);
    }
    self.mailbox->cv.notify_one();
}
@end

namespace {

NSArray<AVCaptureDevice *> *discoverVideoDevices() {
    NSMutableArray<AVCaptureDeviceType> *types = [NSMutableArray arrayWithObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
    if (@available(macOS 14.0, *)) {
        [types addObject:AVCaptureDeviceTypeExternal];
    }
    AVCaptureDeviceDiscoverySession *disc = [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:types
                              mediaType:AVMediaTypeVideo
                               position:AVCaptureDevicePositionUnspecified];
    return disc.devices ?: @[];
}

AVCaptureDevice *selectFrontCamera() {
    NSArray<AVCaptureDevice *> *devs = discoverVideoDevices();
    for (AVCaptureDevice *d in devs) {
        NSString *name = d.localizedName ?: @"";
        if ([name localizedCaseInsensitiveContainsString:@"Front"] ||
            [name localizedCaseInsensitiveContainsString:@"前置"] ||
            d.position == AVCaptureDevicePositionFront) {
            return d;
        }
    }
    return devs.firstObject;
}

int listCamerasMode() {
    @autoreleasepool {
        AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
        NSArray<AVCaptureDevice *> *devs = discoverVideoDevices();
        std::printf("AV_AUTH_STATUS=%ld devices=%lu\n", (long)st, (unsigned long)devs.count);
        for (AVCaptureDevice *d in devs) {
            std::printf("  uid=%s name=\"%s\" pos=%ld\n",
                        d.uniqueID.UTF8String, d.localizedName.UTF8String, (long)d.position);
        }
        return 0;
    }
}

int runCameraSession(OPDFaceEngine &eng,
                     const std::string &mode,
                     int targetFrames,
                     const std::string &tplPath,
                     const std::string &savePpmPath,
                     int detEdge,
                     bool runLive,
                     float cosThresh,
                     float liveThresh,
                     uint64_t timeoutMs) {
    @autoreleasepool {
        std::vector<FaceEmbedding> enrolled;
        if (mode == "verify") {
            if (!loadTemplatesFile(tplPath, enrolled)) {
                std::fprintf(stderr, "FAIL: cannot load template file %s\n", tplPath.c_str());
                return 1;
            }
            std::printf("Loaded %zu enrolled face templates from %s\n", enrolled.size(), tplPath.c_str());
        }

        const auto tStart = SteadyClock::now();
        AVAuthorizationStatus authSt = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
        AVCaptureDevice *dev = selectFrontCamera();
        if (!dev) {
            std::fprintf(stderr, "FAIL: no AVFoundation video device found (authStatus=%ld)\n", (long)authSt);
            return 1;
        }

        NSError *err = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
        if (!input) {
            std::fprintf(stderr, "FAIL: AVCaptureDeviceInput failed (auth=%ld): %s\n",
                         (long)authSt, err ? err.localizedDescription.UTF8String : "unknown");
            return 1;
        }

        AVCaptureSession *session = [[AVCaptureSession alloc] init];
        [session beginConfiguration];
        if ([session canSetSessionPreset:AVCaptureSessionPreset640x480]) {
            session.sessionPreset = AVCaptureSessionPreset640x480;
        }
        if (![session canAddInput:input]) {
            std::fprintf(stderr, "FAIL: cannot add video input\n");
            return 1;
        }
        [session addInput:input];

        AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
        output.alwaysDiscardsLateVideoFrames = YES;
        output.videoSettings = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
        };

        FrameMailbox mailbox;
        mailbox.detEdge = detEdge;
        OPDFaceAvDelegate *del = [[OPDFaceAvDelegate alloc] init];
        del.mailbox = &mailbox;
        dispatch_queue_t q = dispatch_queue_create("org.unixnu.opdface.avcam", DISPATCH_QUEUE_SERIAL);
        [output setSampleBufferDelegate:del queue:q];
        if (![session canAddOutput:output]) {
            std::fprintf(stderr, "FAIL: cannot add video output\n");
            return 1;
        }
        [session addOutput:output];
        [session commitConfiguration];

        const double setupMs = elapsedMs(tStart);
        const auto tRun0 = SteadyClock::now();
        [session startRunning];
        const double startRunMs = elapsedMs(tRun0);

        std::printf("AVCAM_OPEN dev=\"%s\" auth=%ld setup=%.1fms startRunning=%.1fms rss=%.1fMB\n",
                    dev.localizedName.UTF8String, (long)authSt, setupMs, startRunMs, currentRssMb());
        std::fflush(stdout);

        // Strict teardown guard: stop capture & drain delegate queue BEFORE detaching stack mailbox.
        struct AvGuard {
            AVCaptureSession *s;
            AVCaptureVideoDataOutput *o;
            OPDFaceAvDelegate *d;
            dispatch_queue_t q;
            ~AvGuard() {
                [s stopRunning];
                [o setSampleBufferDelegate:nil queue:nil];
                dispatch_sync(q, ^{});
                d.mailbox = nullptr;
            }
        } guard{session, output, del, q};

        std::vector<FaceEmbedding> collected;
        FaceSessionConfig sessCfg;
        sessCfg.cosineThreshold = cosThresh;
        sessCfg.livenessThreshold = liveThresh;
        sessCfg.requireLiveness = runLive && eng.hasLiveness();
        sessCfg.timeoutMs = timeoutMs;
        FaceAuthSession authSess(sessCfg);

        uint64_t lastSeq = 0ULL;
        int framesGot = 0;
        double firstFrameMs = -1.0;
        double sumPrepMs = 0.0, sumDetMs = 0.0, sumLiveMs = 0.0, sumEmbedMs = 0.0;
        int faceFrames = 0, liveRealFrames = 0;
        bool savedOnce = false;
        int savedW = 0, savedH = 0;
        int exitCode = 0;

        const int maxFrames = (mode == "bench") ? std::max(1, targetFrames) : 150;
        const uint64_t hardDeadlineMs = (mode == "bench") ? 12000u : timeoutMs;

        while (framesGot < maxFrames) {
            const uint64_t nowMs = static_cast<uint64_t>(elapsedMs(tStart));
            if (nowMs >= hardDeadlineMs) {
                std::printf("TIMEOUT after %llums (frames=%d)\n",
                            static_cast<unsigned long long>(nowMs), framesGot);
                exitCode = 2;
                break;
            }

            CapturedFrame cf;
            {
                std::unique_lock<std::mutex> lk(mailbox.mu);
                const bool got = mailbox.cv.wait_for(lk, std::chrono::milliseconds(500),
                                                     [&]() { return mailbox.seq > lastSeq; });
                if (!got) continue;
                cf = std::move(mailbox.latest);
                lastSeq = cf.seq;
            }

            framesGot++;
            if (firstFrameMs < 0.0) firstFrameMs = elapsedMs(tStart);
            sumPrepMs += cf.prepMs;

            FaceAnalysisResult r;
            const bool skipDarkWarmup = (mode != "bench" && framesGot <= 2 && cf.lumaMean < 12u);
            if (!skipDarkWarmup) {
                (void)eng.analyze(cf.bgr.data(), cf.w, cf.h, r, runLive, true, 32.0f);
                sumDetMs += r.timings.detMs;
                if (r.primaryIdx >= 0) {
                    faceFrames++;
                    sumLiveMs += r.timings.livenessMs;
                    sumEmbedMs += r.timings.alignMs + r.timings.embedMs;
                    if (r.liveness.valid && r.liveness.labelIdx == 1) liveRealFrames++;
                    if (!savePpmPath.empty() && !savedOnce) {
                        writeBgrAsPpm(savePpmPath, cf.bgr.data(), cf.w, cf.h);
                        savedW = cf.w;
                        savedH = cf.h;
                        savedOnce = true;
                    }
                }
            }
            if (!savePpmPath.empty() && !savedOnce && framesGot == 5) {
                writeBgrAsPpm(savePpmPath, cf.bgr.data(), cf.w, cf.h);
                savedW = cf.w;
                savedH = cf.h;
                savedOnce = true;
            }

            const double tNow = elapsedMs(tStart);
            float sim = -1.0f;
            if (mode == "verify" && r.embedding.valid) {
                sim = bestTemplateSimilarity(r.embedding, enrolled);
            }

            std::printf("F%02d t=%6.1fms seq=%llu src=%dx%d det=%dx%d luma=%3u | prep=%.2fms det=%.2fms faces=%zu",
                        framesGot, tNow, static_cast<unsigned long long>(cf.seq),
                        cf.srcW, cf.srcH, cf.w, cf.h, cf.lumaMean,
                        cf.prepMs, r.timings.detMs, r.faces.size());
            if (r.primaryIdx >= 0) {
                const auto &f = r.faces[static_cast<size_t>(r.primaryIdx)];
                std::printf(" box=%.0fx%.0f(%.2f) live=%.3f(%s,%.2fms) emb=%.2fms",
                            f.w, f.h, f.score,
                            r.liveness.realScore,
                            r.liveness.valid ? (r.liveness.labelIdx == 1 ? "REAL" : "FAKE") : "OFF",
                            r.timings.livenessMs,
                            r.timings.alignMs + r.timings.embedMs);
                if (mode == "verify") std::printf(" cos=%.4f", sim);
            }
            std::printf("\n");
            std::fflush(stdout);

            if (mode == "enroll" && r.primaryIdx >= 0 && r.embedding.valid) {
                const bool liveOk = !runLive || !eng.hasLiveness() ||
                                    (r.liveness.valid && r.liveness.labelIdx == 1 && r.liveness.realScore >= liveThresh);
                if (liveOk) {
                    collected.push_back(r.embedding);
                    std::printf("  ENROLL captured %zu/%d (live=%.3f)\n",
                                collected.size(), targetFrames, r.liveness.realScore);
                    if (static_cast<int>(collected.size()) >= targetFrames) {
                        if (!saveTemplatesFile(tplPath, collected)) {
                            std::fprintf(stderr, "FAIL: saveTemplatesFile(%s)\n", tplPath.c_str());
                            exitCode = 1;
                        } else {
                            std::printf("ENROLL_OK saved %zu templates to %s in %.1fms\n",
                                        collected.size(), tplPath.c_str(), elapsedMs(tStart));
                        }
                        break;
                    }
                }
            } else if (mode == "verify") {
                FaceFrameObservation obs;
                obs.elapsedMs = static_cast<uint64_t>(tNow);
                obs.hasFace = (r.primaryIdx >= 0);
                if (obs.hasFace) {
                    obs.detScore = r.faces[static_cast<size_t>(r.primaryIdx)].score;
                    obs.liveValid = r.liveness.valid;
                    obs.liveLabel = r.liveness.labelIdx;
                    obs.liveScore = r.liveness.realScore;
                    obs.embedValid = r.embedding.valid;
                    obs.cosineSim = sim;
                }
                const FaceSessionVerdict v = authSess.evaluate(obs);
                if (v == FaceSessionVerdict::Unlocked) {
                    std::printf("VERIFY_UNLOCKED in %.1fms (frames=%d, firstFrame=%.1fms, cos=%.4f, live=%.3f)\n",
                                elapsedMs(tStart), framesGot, firstFrameMs, sim, r.liveness.realScore);
                    exitCode = 0;
                    break;
                } else if (v == FaceSessionVerdict::RejectedSpoof) {
                    std::printf("VERIFY_REJECTED_SPOOF in %.1fms (spoofCount=%u)\n",
                                elapsedMs(tStart), authSess.spoofRejects());
                    exitCode = 3;
                    break;
                } else if (v == FaceSessionVerdict::RejectedMismatch) {
                    std::printf("VERIFY_REJECTED_MISMATCH in %.1fms (mismatchCount=%u)\n",
                                elapsedMs(tStart), authSess.mismatchRejects());
                    exitCode = 4;
                    break;
                } else if (v == FaceSessionVerdict::TimedOut) {
                    std::printf("VERIFY_TIMED_OUT in %.1fms\n", elapsedMs(tStart));
                    exitCode = 2;
                    break;
                }
            }
        }

        const double totalMs = elapsedMs(tStart);
        std::printf("SUMMARY mode=%s frames=%d faceFrames=%d liveReal=%d | setup=%.1fms startRun=%.1fms firstFrame=%.1fms total=%.1fms | "
                    "avgPrep=%.2fms avgDet=%.2fms avgLive=%.2fms avgEmbed=%.2fms rss=%.1fMB%s\n",
                    mode.c_str(), framesGot, faceFrames, liveRealFrames,
                    setupMs, startRunMs, firstFrameMs, totalMs,
                    framesGot ? (sumPrepMs / framesGot) : 0.0,
                    framesGot ? (sumDetMs / framesGot) : 0.0,
                    faceFrames ? (sumLiveMs / faceFrames) : 0.0,
                    faceFrames ? (sumEmbedMs / faceFrames) : 0.0,
                    currentRssMb(),
                    savedOnce ? (" saved=" + savePpmPath + "(" + std::to_string(savedW) + "x" + std::to_string(savedH) + ")").c_str() : "");
        return exitCode;
    }
}

} // namespace

int main(int argc, char **argv) {
    std::string modelDir;
    std::string mode;
    std::string arg1, arg2;
    std::string savePpm;
    int threads = 4;
    int detEdge = 320;
    int countArg = 15;
    bool lowPrec = false;
    bool runLive = true;
    float cosThresh = kDefaultCosineThresh;
    float liveThresh = kDefaultLivenessThresh;
    uint64_t timeoutMs = 4500u;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--list-cams") {
            return listCamerasMode();
        } else if (a == "--models" && i + 1 < argc) {
            modelDir = argv[++i];
        } else if (a == "--threads" && i + 1 < argc) {
            threads = std::atoi(argv[++i]);
        } else if (a == "--det-edge" && i + 1 < argc) {
            detEdge = std::atoi(argv[++i]);
        } else if (a == "--low-prec") {
            lowPrec = true;
        } else if (a == "--no-liveness") {
            runLive = false;
        } else if (a == "--cosine-thresh" && i + 1 < argc) {
            cosThresh = std::strtof(argv[++i], nullptr);
        } else if (a == "--live-thresh" && i + 1 < argc) {
            liveThresh = std::strtof(argv[++i], nullptr);
        } else if (a == "--timeout-ms" && i + 1 < argc) {
            timeoutMs = static_cast<uint64_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (a == "--save" && i + 1 < argc) {
            savePpm = argv[++i];
        } else if (a == "--image" && i + 1 < argc) {
            mode = "image";
            arg1 = argv[++i];
        } else if (a == "--compare" && i + 2 < argc) {
            mode = "compare";
            arg1 = argv[++i];
            arg2 = argv[++i];
        } else if (a == "--bench-cam") {
            mode = "bench";
            if (i + 1 < argc && argv[i + 1][0] != '-') countArg = std::atoi(argv[++i]);
        } else if (a == "--enroll" && i + 1 < argc) {
            mode = "enroll";
            arg1 = argv[++i];
            countArg = 5;
            if (i + 1 < argc && argv[i + 1][0] != '-') countArg = std::atoi(argv[++i]);
        } else if (a == "--verify" && i + 1 < argc) {
            mode = "verify";
            arg1 = argv[++i];
        } else {
            printUsage(argv[0]);
            return 1;
        }
    }

    if (modelDir.empty() || mode.empty()) {
        printUsage(argv[0]);
        return 1;
    }

    FaceEngineConfig cfg;
    cfg.yunetPath    = modelDir + "/yunet.mnn";
    cfg.sfacePath    = modelDir + "/sface.mnn";
    cfg.livenessPath = runLive ? (modelDir + "/minifasnet.mnn") : "";
    cfg.numThreads   = threads;
    cfg.lowPrecision = lowPrec;

    const auto tLoad0 = SteadyClock::now();
    OPDFaceEngine eng;
    std::string err;
    if (!eng.init(cfg, &err)) {
        std::fprintf(stderr, "FAIL: engine init: %s\n", err.c_str());
        return 1;
    }
    std::printf("ENGINE_INIT ok=%.1fms threads=%d lowPrec=%d live=%d rss=%.1fMB\n",
                elapsedMs(tLoad0), threads, lowPrec ? 1 : 0, eng.hasLiveness() ? 1 : 0, currentRssMb());
    std::fflush(stdout);

    if (mode == "image") return runImageMode(eng, arg1, detEdge, runLive);
    if (mode == "compare") return runCompareMode(eng, arg1, arg2, detEdge, runLive, cosThresh);
    return runCameraSession(eng, mode, countArg, arg1, savePpm, detEdge, runLive,
                            cosThresh, liveThresh, timeoutMs);
}
