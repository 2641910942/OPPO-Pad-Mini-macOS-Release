// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Native macOS 27.3 CoreMediaIO Camera Extension (CMIOExtension).
// Exposes Front 8MP (SC820CS, 816x612 @ 30fps) & Rear 13MP (SC1320CS, 1052x780 @ 30fps)
// with zero-copy IOSurface NV12 ('420v'), 4-way upright auto-rotation, and strict lazy power-down.

#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/audio/IOAudioTypes.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <os/log.h>
#include <bsm/libbsm.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <libproc.h>
#include <pthread/qos.h>
#include <signal.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

#include "OPDCameraClient.h"
#include "OPDCameraFaceBridgeProto.h"
#include "OPDRaw10Isp.h"
#include "OPDCameraFormatList.h"
#include "../OPDFace/OPDFaceCore.h"
#include "../OPDUnlock/OPDCurtainPolicy.h"
#include "../OPDUnlock/OPDIdleDisplayStatus.h"
#include "OPDRawHdIsp.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

using namespace opd2515_cam;
using namespace opd2515_cam_client;
using namespace opd2515_isp;
using namespace opd2515_hd;

// Drift guards: OPDCameraFormatList.h constants must equal the SDK FourCC values.
static_assert(opdcamera::kOpdCameraTransportBuiltIn == static_cast<uint32_t>(kIOAudioDeviceTransportTypeBuiltIn),
              "kOpdCameraTransportBuiltIn drifted from kIOAudioDeviceTransportTypeBuiltIn");
static_assert(opdcamera::kOpdCameraTransportOther == static_cast<uint32_t>(kIOAudioDeviceTransportTypeOther),
              "kOpdCameraTransportOther drifted from kIOAudioDeviceTransportTypeOther");

static os_log_t gLog = nullptr;

// Shared singleton managing the single kernel CSID0/TFE0 pipeline across Front & Rear devices.
@class OPDCameraStreamSource;

static inline uint32_t desiredModeForFormat(CamId cam, uint32_t w, uint32_t h) {
    if (cam == kCamFront) {
        return (w > kFrontBinW || h > kFrontBinH) ? kCamModeFull : kCamModeBinned;
    }
    return (w > kRearBinW || h > kRearBinH) ? kCamModeFull : kCamModeBinned;
}

class HardwareCoordinator {
public:
    static HardwareCoordinator &shared() {
        static HardwareCoordinator inst;
        return inst;
    }

    bool probeCaps(uint64_t out[4]) {
        std::lock_guard<std::mutex> lk(mu_);
        return client_.getCaps(out);
    }

    uint32_t clampMode(uint32_t reqMode) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!client_.isOpen() && !client_.open()) return kCamModeBinned;
        return client_.supportsFullRes() ? reqMode : kCamModeBinned;
    }

    bool acquireStream(CamId cam, uint32_t reqMode, OPDCameraStreamSource *owner,
                       CamStreamInfo *outInfo, uint32_t *outActualMode = nullptr) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!client_.open()) {
            return false;
        }
        const uint32_t mode = client_.supportsFullRes() ? reqMode : kCamModeBinned;
        if (faceBridgeActive_) {
            // Desktop CMIO client preempts lockscreen face bridge cleanly.
            faceBridgeActive_ = false;
            client_.stopStream(activeCam_);
        }
        if (activeOwner_ == owner && activeCam_ == cam && activeMode_ == mode) {
            if (outInfo) *outInfo = activeInfo_;
            if (outActualMode) *outActualMode = activeMode_;
            return true;
        }
        if (activeOwner_ != nullptr) {
            // Preempt previous device or switch sensor mode cleanly (single CSID0/TFE0 pipeline)
            client_.stopStream(activeCam_);
            activeOwner_ = nullptr;
        }
        CamStreamInfo info = {};
        if (!client_.startStream(cam, &info, mode)) {
            return false;
        }
        activeCam_   = cam;
        activeMode_  = mode;
        activeInfo_  = info;
        activeOwner_ = owner;
        if (outInfo) *outInfo = info;
        if (outActualMode) *outActualMode = mode;
        return true;
    }

    void releaseStream(CamId cam, OPDCameraStreamSource *owner) {
        std::lock_guard<std::mutex> lk(mu_);
        if (activeOwner_ == owner) {
            client_.stopStream(cam);
            activeOwner_ = nullptr;
        }
    }

    bool acquireFaceBridgeStream(CamStreamInfo *outInfo) {
        std::lock_guard<std::mutex> lk(mu_);
        if (activeOwner_ != nullptr || faceBridgeActive_) {
            return false; // never preempt desktop camera apps or overlap bridge sessions
        }
        CamStreamInfo info = {};
        if (!client_.startStream(kCamFront, &info, kCamModeBinned)) {
            return false;
        }
        activeCam_        = kCamFront;
        activeMode_       = kCamModeBinned;
        activeInfo_       = info;
        faceBridgeActive_ = true;
        if (outInfo) *outInfo = info;
        return true;
    }

    void releaseFaceBridgeStream() {
        std::lock_guard<std::mutex> lk(mu_);
        if (faceBridgeActive_) {
            client_.stopStream(kCamFront);
            faceBridgeActive_ = false;
        }
    }

    bool isFaceBridgeActive() {
        std::lock_guard<std::mutex> lk(mu_);
        return faceBridgeActive_;
    }

    int waitFrame(uint64_t lastSeq, uint32_t timeoutMs, CamFrameEvent *ev) {
        // Blocking wait runs outside mutex so stop/switch never deadlocks!
        return client_.waitFrame(lastSeq, timeoutMs, ev);
    }

    const uint8_t *slotData(uint32_t slotIdx, uint32_t expectedSlotBytes = 0u) {
        return client_.slotData(slotIdx, expectedSlotBytes);
    }

    const Opd2515CamShmHeader *header() {
        return client_.header();
    }

    bool isOwner(OPDCameraStreamSource *owner) {
        std::lock_guard<std::mutex> lk(mu_);
        return activeOwner_ == owner;
    }

private:
    std::mutex               mu_;
    OPDCameraClient          client_;
    CamId                    activeCam_        = kCamFront;
    uint32_t                 activeMode_       = kCamModeBinned;
    CamStreamInfo            activeInfo_       = {};
    OPDCameraStreamSource   *activeOwner_      = nullptr;
    bool                     faceBridgeActive_ = false;
};

@interface OPDCameraStreamSource : NSObject <CMIOExtensionStreamSource>
@property (nonatomic, strong) CMIOExtensionStream *stream;
@property (nonatomic, assign) CamId camId;
@property (nonatomic, assign) uint32_t outW;
@property (nonatomic, assign) uint32_t outH;
@property (nonatomic, strong) NSArray<CMIOExtensionStreamFormat *> *streamFormats;
- (instancetype)initWithCamId:(CamId)camId
                localizedName:(NSString *)name
                     streamID:(NSUUID *)streamID
                        width:(uint32_t)w
                       height:(uint32_t)h;
@end

@implementation OPDCameraStreamSource {
    std::vector<std::pair<uint32_t, uint32_t>> _fmtDims;
    std::vector<CMVideoFormatDescriptionRef>   _fmtDescs;
    NSUInteger                  _activeFormatIdx;
    uint32_t                    _activeHwMode;
    CVPixelBufferPoolRef        _pool;
    std::mutex                  _poolMu;
    std::atomic<bool>           _running;
    std::atomic<int>            _startCount;
    std::thread                 _worker;
    std::mutex                  _ctlMu;
    CamStreamInfo               _hwInfo;
    IspState                    _isp;
    std::vector<uint16_t>       _unpacked;
    std::vector<uint8_t>        _rgbScratch;
    std::vector<uint8_t>        _yScratch;
}

- (void)rebuildPoolLockedForWidth:(uint32_t)w height:(uint32_t)h {
    if (_pool) {
        CVPixelBufferPoolRelease(_pool);
        _pool = nullptr;
    }
    _outW = w;
    _outH = h;
    NSDictionary *poolAttrs = @{
        (id)kCVPixelBufferPoolMinimumBufferCountKey : @6,
    };
    NSDictionary *pbAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey     : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey               : @(w),
        (id)kCVPixelBufferHeightKey              : @(h),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                            (__bridge CFDictionaryRef)pbAttrs, &_pool);
}

- (instancetype)initWithCamId:(CamId)camId
                localizedName:(NSString *)name
                     streamID:(NSUUID *)streamID
                        width:(uint32_t)w
                       height:(uint32_t)h {
    self = [super init];
    if (!self) return nil;

    _camId           = camId;
    _activeFormatIdx = 0;
    _pool            = nullptr;
    _running         = false;
    _startCount      = 0;
    opd2515_isp::hd::initHdIspState(&_isp);

    // Format order contract lives in OPDCameraFormatList.h (shared with the Gate C host test):
    // full-sensor unbinned resolution FIRST (13MP rear / 8MP front), followed by 30fps binned
    // native resolution and standard 1080p/720p/480p modes.
    (void)w;
    (void)h;
    {
        uint32_t dims[5][2] = {};
        const bool isRear = (camId == kCamRear);
        const uint32_t fullW = isRear ? kRearFullW : kFrontFullW;
        const uint32_t fullH = isRear ? kRearFullH : kFrontFullH;
        const uint32_t binW  = isRear ? kRearBinW  : kFrontBinW;
        const uint32_t binH  = isRear ? kRearBinH  : kFrontBinH;
        const uint32_t nFmt = opdcamera::opdCameraHdFormatOrder(fullW, fullH, binW, binH, isRear, dims);
        for (uint32_t i = 0; i < nFmt; ++i) {
            _fmtDims.push_back({ dims[i][0], dims[i][1] });
        }
    }
    _activeHwMode = desiredModeForFormat(camId, _fmtDims[0].first, _fmtDims[0].second);

    NSMutableArray<CMIOExtensionStreamFormat *> *fmts = [NSMutableArray array];
    for (const auto &dim : _fmtDims) {
        const bool isHd = formatIsBt709(dim.second);
        const bool isFull = (desiredModeForFormat(camId, dim.first, dim.second) == kCamModeFull);
        CMTime maxDur = CMTimeMake(1, isFull ? 20 : 30);
        CMTime minDur = CMTimeMake(1, 30);
        NSDictionary *fdExt = @{
            (id)kCVImageBufferColorPrimariesKey   : (id)kCVImageBufferColorPrimaries_ITU_R_709_2,
            (id)kCVImageBufferTransferFunctionKey : (id)kCVImageBufferTransferFunction_ITU_R_709_2,
            (id)kCVImageBufferYCbCrMatrixKey      : (id)(isHd ? kCVImageBufferYCbCrMatrix_ITU_R_709_2
                                                              : kCVImageBufferYCbCrMatrix_ITU_R_601_4),
        };
        CMVideoFormatDescriptionRef fd = nullptr;
        CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
                                       kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                       static_cast<int32_t>(dim.first),
                                       static_cast<int32_t>(dim.second),
                                       (__bridge CFDictionaryRef)fdExt,
                                       &fd);
        if (fd) {
            _fmtDescs.push_back(fd);
            CMIOExtensionStreamFormat *fmt =
                [[CMIOExtensionStreamFormat alloc] initWithFormatDescription:fd
                                                            maxFrameDuration:maxDur
                                                            minFrameDuration:minDur
                                                         validFrameDurations:nil];
            [fmts addObject:fmt];
        }
    }
    _streamFormats = [fmts copy];
    {
        std::lock_guard<std::mutex> plk(_poolMu);
        [self rebuildPoolLockedForWidth:_fmtDims[0].first height:_fmtDims[0].second];
    }

    _stream = [[CMIOExtensionStream alloc] initWithLocalizedName:name
                                                        streamID:streamID
                                                       direction:CMIOExtensionStreamDirectionSource
                                                       clockType:CMIOExtensionStreamClockTypeHostTime
                                                          source:self];
    return self;
}

- (void)dealloc {
    [self stopWorkerLocked];
    {
        std::lock_guard<std::mutex> plk(_poolMu);
        if (_pool) { CVPixelBufferPoolRelease(_pool); _pool = nullptr; }
    }
    for (CMVideoFormatDescriptionRef fd : _fmtDescs) {
        if (fd) CFRelease(fd);
    }
    _fmtDescs.clear();
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats {
    return _streamFormats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:
        CMIOExtensionPropertyStreamActiveFormatIndex,
        CMIOExtensionPropertyStreamFrameDuration,
        nil];
}

- (nullable CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError * _Nullable *)outError {
    CMIOExtensionStreamProperties *props = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) {
        std::lock_guard<std::mutex> plk(_poolMu);
        props.activeFormatIndex = @(_activeFormatIdx);
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
        uint32_t w = 0u, h = 0u;
        {
            std::lock_guard<std::mutex> plk(_poolMu);
            w = _outW;
            h = _outH;
        }
        const uint32_t effMode = HardwareCoordinator::shared().clampMode(desiredModeForFormat(_camId, w, h));
        const bool isFull = (effMode == kCamModeFull);
        CMTime dur = CMTimeMake(1, isFull ? 20 : 30);
        props.frameDuration = CFBridgingRelease(CMTimeCopyAsDictionary(dur, kCFAllocatorDefault));
    }
    return props;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties
                      error:(NSError * _Nullable *)outError {
    if (streamProperties.activeFormatIndex != nil) {
        const NSUInteger idx = streamProperties.activeFormatIndex.unsignedIntegerValue;
        std::lock_guard<std::mutex> plk(_poolMu);
        if (idx < _fmtDims.size() && idx != _activeFormatIdx) {
            _activeFormatIdx = idx;
            [self rebuildPoolLockedForWidth:_fmtDims[idx].first height:_fmtDims[idx].second];
            os_log(gLog, "cam=%u switched format[%lu] -> %ux%u",
                   static_cast<unsigned>(_camId), static_cast<unsigned long>(idx), _outW, _outH);
        }
    }
    return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client {
    return YES;
}

- (void)captureLoop {
    // Run camera ISP & frame pump at USER_INTERACTIVE QoS so scheduler keeps us on performance cores
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    dispatch_queue_t ispQueue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);

    const uint32_t blackLevel = (_camId == kCamFront) ? 65u : 64u;
    const bool mirrorX        = false;   // as from a Mac's own camera: programs mirror the front picture in their own preview, the others in a call get it as it is
    uint64_t lastSeq = 0ULL;
    opd2515_isp::hd::initHdIspState(&_isp);
    std::unique_ptr<HdPipeline> rows; // OPDRawHdIsp.h, made when the first picture of 1920x1080 or 1280x720 is wanted

    while (_running.load(std::memory_order_relaxed)) {
        if (!HardwareCoordinator::shared().isOwner(self)) {
            break;
        }
        uint32_t reqOutW = 0u, reqOutH = 0u;
        {
            std::lock_guard<std::mutex> plk(_poolMu);
            reqOutW = _outW;
            reqOutH = _outH;
        }
        const uint32_t wantMode = HardwareCoordinator::shared().clampMode(
            desiredModeForFormat(_camId, reqOutW, reqOutH));
        if (wantMode != _activeHwMode) {
            CamStreamInfo newInfo = {};
            uint32_t actualMode = kCamModeBinned;
            if (HardwareCoordinator::shared().acquireStream(_camId, wantMode, self, &newInfo, &actualMode)) {
                _hwInfo = newInfo;
                _activeHwMode = actualMode;
                lastSeq = 0ULL;
                os_log(gLog, "cam=%u live-switched sensor mode -> %u (%ux%u)",
                       static_cast<unsigned>(_camId), actualMode, _hwInfo.width, _hwInfo.height);
            } else {
                usleep(20000);
                continue;
            }
        }

        CamFrameEvent ev = {};
        const int rc = HardwareCoordinator::shared().waitFrame(lastSeq, 100u, &ev);
        if (rc == 1) continue; // timeout, re-check _running
        if (rc < 0) {
            usleep(10000);
            continue;
        }
        if (!HardwareCoordinator::shared().isOwner(self)) {
            break; // preempted while blocked in waitFrame; never read another stream's slot stride
        }
        lastSeq = ev.seq;

        const uint8_t *raw = HardwareCoordinator::shared().slotData(ev.slotIdx, _hwInfo.slotBytes);
        if (!raw) continue;

        CVPixelBufferRef pb = nullptr;
        uint32_t outW = 0u, outH = 0u;
        {
            std::lock_guard<std::mutex> plk(_poolMu);
            if (!_pool) continue;
            outW = _outW;
            outH = _outH;
            if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pool, &pb) != kCVReturnSuccess || !pb) {
                continue;
            }
        }

        const uint32_t hwW = _hwInfo.width;
        const uint32_t hwH = _hwInfo.height;
        const uint32_t hwStride = _hwInfo.stride;
        if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
            uint8_t *dstY  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            uint8_t *dstUV = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            const uint32_t yStride  = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(pb, 0));
            const uint32_t uvStride = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
            const uint32_t rotCw = computeUprightRotationCw(_camId, ev.displayRotDeg);

            constexpr size_t kSlices = 6;
            AwbAccum sliceAwb[kSlices] = {};
            AwbAccum *sliceAwbPtr = sliceAwb;
            const IspState ispSnap = _isp;
            const IspState *ispSnapPtr = &ispSnap;

            HdPipeline *pipe = nullptr;
            if (isHdFormat(outW, outH)) {
                if (!rows) rows.reset(new (std::nothrow) HdPipeline());
                if (rows && rows->prepare(hwW, hwH, hwStride, blackLevel, rotCw, mirrorX, outW, outH)) pipe = rows.get();
            }
            if (pipe) {
                // 1920x1080 and 1280x720: row by row, and only the part of the frame that is shown
                static_assert(kHdSlices <= kSlices, "each slice has its colour sums");
                const HdFrame frame = pipe->frame(raw, ispSnap);
                const HdFrame *framePtr = &frame;
                fillHdBars(pipe->plan, dstY, yStride, dstUV, uvStride);
                dispatch_apply(kHdSlices, ispQueue, ^(size_t s) {
                    renderHdSlice(pipe->plan, *framePtr, static_cast<uint32_t>(s), kHdSlices, &pipe->scratch[s],
                                  dstY, yStride, dstUV, uvStride, &sliceAwbPtr[s]);
                });
            } else {
                if (_unpacked.size() < static_cast<size_t>(hwW) * hwH) {
                    _unpacked.resize(static_cast<size_t>(hwW) * hwH);
                }
                uint16_t *bayerPtr = _unpacked.data();
                dispatch_apply(kSlices, ispQueue, ^(size_t s) {
                    const uint32_t y0 = static_cast<uint32_t>((s * hwH) / kSlices);
                    const uint32_t y1 = (s + 1 == kSlices) ? hwH : static_cast<uint32_t>(((s + 1) * hwH) / kSlices);
                    opd2515_isp::hd::unpackRaw10Slice(raw, hwW, hwH, hwStride, blackLevel, bayerPtr, y0, y1);
                });

                if (opd2515_isp::hd::isDirect1To1Path(hwW, hwH, rotCw, outW, outH)) {
                    dispatch_apply(kSlices, ispQueue, ^(size_t s) {
                        const uint32_t y0 = (static_cast<uint32_t>((s * outH) / kSlices)) & ~1u;
                        const uint32_t y1 = (s + 1 == kSlices)
                            ? outH : ((static_cast<uint32_t>(((s + 1) * outH) / kSlices)) & ~1u);
                        opd2515_isp::hd::demosaicDirect1To1ToNv12Slice(
                            bayerPtr, hwW, hwH, rotCw, dstY, yStride, dstUV, uvStride,
                            y0, y1, ispSnapPtr, &sliceAwbPtr[s], mirrorX);
                    });
                } else {
                    const size_t rgbBytes = static_cast<size_t>(hwW) * hwH * 3u;
                    if (_rgbScratch.size() < rgbBytes) _rgbScratch.resize(rgbBytes);
                    uint8_t *rgbPtr = _rgbScratch.data();

                    dispatch_apply(kSlices, ispQueue, ^(size_t s) {
                        const uint32_t y0 = static_cast<uint32_t>((s * hwH) / kSlices);
                        const uint32_t y1 = (s + 1 == kSlices) ? hwH : static_cast<uint32_t>(((s + 1) * hwH) / kSlices);
                        opd2515_isp::hd::demosaicBayerToRgb888Slice(
                            bayerPtr, hwW, hwH, rgbPtr, y0, y1, ispSnapPtr, &sliceAwbPtr[s]);
                    });
                    dispatch_apply(kSlices, ispQueue, ^(size_t s) {
                        const uint32_t y0 = (static_cast<uint32_t>((s * outH) / kSlices)) & ~1u;
                        const uint32_t y1 = (s + 1 == kSlices)
                            ? outH : ((static_cast<uint32_t>(((s + 1) * outH) / kSlices)) & ~1u);
                        opd2515_isp::hd::scaleRotateRgb888ToNv12Slice(
                            rgbPtr, hwW, hwH, rotCw, dstY, yStride, dstUV, uvStride,
                            outW, outH, y0, y1, mirrorX);
                    });
                }
            }

            const opd2515_isp::hd::ActiveRect ar =
                opd2515_isp::hd::computeActiveRect(hwW, hwH, rotCw, outW, outH);
            const size_t yBytes = static_cast<size_t>(yStride) * outH;
            if (_yScratch.size() < yBytes) _yScratch.resize(yBytes);
            uint8_t *yCopyPtr = _yScratch.data();
            dispatch_apply(kSlices, ispQueue, ^(size_t s) {
                const uint32_t y0 = static_cast<uint32_t>((s * outH) / kSlices);
                const uint32_t y1 = (s + 1 == kSlices) ? outH : static_cast<uint32_t>(((s + 1) * outH) / kSlices);
                if (y1 > y0) {
                    std::memcpy(yCopyPtr + static_cast<size_t>(y0) * yStride,
                                dstY + static_cast<size_t>(y0) * yStride,
                                static_cast<size_t>(y1 - y0) * yStride);
                }
            });
            dispatch_apply(kSlices, ispQueue, ^(size_t s) {
                const uint32_t y0 = ar.offY + static_cast<uint32_t>((s * ar.fitH) / kSlices);
                const uint32_t y1 = (s + 1 == kSlices)
                    ? (ar.offY + ar.fitH) : (ar.offY + static_cast<uint32_t>(((s + 1) * ar.fitH) / kSlices));
                opd2515_isp::hd::sharpenYPlaneSlice(yCopyPtr, yStride, dstY, yStride, ar, y0, y1);
            });

            AwbAccum totalAwb = {};
            for (size_t s = 0; s < kSlices; ++s) {
                totalAwb.sumR    += sliceAwb[s].sumR;
                totalAwb.sumG    += sliceAwb[s].sumG;
                totalAwb.sumB    += sliceAwb[s].sumB;
                totalAwb.samples += sliceAwb[s].samples;
            }
            updateIspAwb(&_isp, totalAwb);
            CVPixelBufferUnlockBaseAddress(pb, 0);

            const bool isHd = formatIsBt709(outH);
            CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey,
                                  kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
            CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey,
                                  kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
            CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                                  isHd ? kCVImageBufferYCbCrMatrix_ITU_R_709_2 : kCVImageBufferYCbCrMatrix_ITU_R_601_4,
                                  kCVAttachmentMode_ShouldPropagate);

            CMVideoFormatDescriptionRef fdesc = nullptr;
            if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fdesc) == noErr && fdesc) {
                const CMTime pts = CMClockGetTime(CMClockGetHostTimeClock());
                const uint64_t hostNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                CMSampleTimingInfo timing = {};
                timing.duration              = CMTimeMake(1, (_activeHwMode == kCamModeFull) ? 20 : 30);
                timing.presentationTimeStamp = pts;
                timing.decodeTimeStamp       = kCMTimeInvalid;

                CMSampleBufferRef sb = nullptr;
                if (CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, nullptr, nullptr,
                                                       fdesc, &timing, &sb) == noErr && sb) {
                    [_stream sendSampleBuffer:sb
                                discontinuity:CMIOExtensionStreamDiscontinuityFlagNone
                        hostTimeInNanoseconds:hostNs];
                    CFRelease(sb);
                }
                CFRelease(fdesc);
            }
        }
        CVPixelBufferRelease(pb);
    }
}

- (void)stopWorkerLocked {
    _running.store(false, std::memory_order_relaxed);
    if (_worker.joinable()) {
        _worker.join();
    }
    HardwareCoordinator::shared().releaseStream(_camId, self);
}

- (BOOL)startStreamAndReturnError:(NSError * _Nullable *)outError {
    std::lock_guard<std::mutex> lk(_ctlMu);
    const int prev = _startCount.fetch_add(1);
    if (prev > 0 && _running.load()) {
        return YES;
    }
    uint32_t startW = 0u, startH = 0u;
    {
        std::lock_guard<std::mutex> plk(_poolMu);
        startW = _outW;
        startH = _outH;
    }
    const uint32_t mode = desiredModeForFormat(_camId, startW, startH);
    uint32_t actualMode = kCamModeBinned;
    if (!HardwareCoordinator::shared().acquireStream(_camId, mode, self, &_hwInfo, &actualMode)) {
        _startCount.fetch_sub(1);
        os_log_error(gLog, "startStream failed for cam=%u mode=%u", static_cast<unsigned>(_camId), mode);
        if (outError) {
            *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:-50 userInfo:nil];
        }
        return NO;
    }
    _activeHwMode = actualMode;
    os_log(gLog, "startStream OK cam=%u mode=%u(req=%u) %ux%u stride=%u -> NV12 %ux%u",
           static_cast<unsigned>(_camId), actualMode, mode, _hwInfo.width, _hwInfo.height, _hwInfo.stride, startW, startH);
    _running.store(true, std::memory_order_relaxed);
    _worker = std::thread([self]() {
        @autoreleasepool {
            [self captureLoop];
        }
    });
    return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError * _Nullable *)outError {
    std::lock_guard<std::mutex> lk(_ctlMu);
    const int rem = _startCount.fetch_sub(1) - 1;
    if (rem > 0) {
        return YES;
    }
    _startCount.store(0);
    [self stopWorkerLocked];
    os_log(gLog, "stopStream OK cam=%u (hardware powered OFF)", static_cast<unsigned>(_camId));
    return YES;
}

@end

@interface OPDCameraDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property (nonatomic, strong) CMIOExtensionDevice *device;
@property (nonatomic, strong) OPDCameraStreamSource *streamSource;
@property (nonatomic, copy) NSString *modelName;
@property (nonatomic, assign) BOOL canBeDefault;
@property (nonatomic, assign) uint32_t transportType;
- (instancetype)initWithCamId:(CamId)camId
                localizedName:(NSString *)name
                    modelName:(NSString *)model
                     deviceID:(NSUUID *)devID
               legacyDeviceID:(NSString *)legacyID
                     streamID:(NSUUID *)streamID
                        width:(uint32_t)w
                       height:(uint32_t)h
                 canBeDefault:(BOOL)canBeDefault
                transportType:(uint32_t)transportType;
@end

@implementation OPDCameraDeviceSource

- (instancetype)initWithCamId:(CamId)camId
                localizedName:(NSString *)name
                    modelName:(NSString *)model
                     deviceID:(NSUUID *)devID
               legacyDeviceID:(NSString *)legacyID
                     streamID:(NSUUID *)streamID
                        width:(uint32_t)w
                       height:(uint32_t)h
                 canBeDefault:(BOOL)canBeDefault
                transportType:(uint32_t)transportType {
    self = [super init];
    if (!self) return nil;

    _modelName     = [model copy];
    _canBeDefault  = canBeDefault;
    _transportType = transportType;
    _device = [[CMIOExtensionDevice alloc] initWithLocalizedName:name
                                                        deviceID:devID
                                                  legacyDeviceID:legacyID
                                                          source:self];
    _streamSource = [[OPDCameraStreamSource alloc] initWithCamId:camId
                                                   localizedName:[name stringByAppendingString:@" Stream"]
                                                        streamID:streamID
                                                           width:w
                                                          height:h];
    NSError *err = nil;
    if (![_device addStream:_streamSource.stream error:&err]) {
        os_log_error(gLog, "addStream failed for %{public}@: %{public}@", name, err);
    }
    return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:
        CMIOExtensionPropertyDeviceModel,
        CMIOExtensionPropertyDeviceTransportType,
        CMIOExtensionPropertyDeviceCanBeDefaultInputDevice,
        nil];
}

- (nullable CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError * _Nullable *)outError {
    CMIOExtensionDeviceProperties *props = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) {
        props.model = _modelName;
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) {
        props.transportType = @(_transportType);
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(_canBeDefault)]
                    forProperty:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice];
    }
    return props;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties
                      error:(NSError * _Nullable *)outError {
    return YES;
}

@end

@interface OPDCameraProviderSource : NSObject <CMIOExtensionProviderSource>
@property (nonatomic, strong) CMIOExtensionProvider *provider;
@property (nonatomic, strong) OPDCameraDeviceSource *frontDev;
@property (nonatomic, strong) OPDCameraDeviceSource *rearDev;
- (instancetype)initWithClientQueue:(dispatch_queue_t)queue;
@end

@implementation OPDCameraProviderSource

- (instancetype)initWithClientQueue:(dispatch_queue_t)queue {
    self = [super init];
    if (!self) return nil;

    _provider = [[CMIOExtensionProvider alloc] initWithSource:self clientQueue:queue];

    _frontDev = [[OPDCameraDeviceSource alloc]
        initWithCamId:kCamFront
        localizedName:@"OPPO Pad Mini Front Camera"
            modelName:@"OPD2515 SC820CS 8MP"
             deviceID:[[NSUUID alloc] initWithUUIDString:@"A5000001-09D2-5150-820C-500000000001"]
       legacyDeviceID:@"opd2515-front-sc820cs"
             streamID:[[NSUUID alloc] initWithUUIDString:@"A5000001-09D2-5150-820C-500000000011"]
                width:kFrontBinW / 2u   // 816
               height:kFrontBinH / 2u   // 612
         canBeDefault:YES
        transportType:opdcamera::kOpdCameraTransportBuiltIn];

    _rearDev = [[OPDCameraDeviceSource alloc]
        initWithCamId:kCamRear
        localizedName:@"OPPO Pad Mini Rear Camera"
            modelName:@"OPD2515 SC1320CS 13MP"
             deviceID:[[NSUUID alloc] initWithUUIDString:@"A5000002-09D2-5150-1320-C50000000002"]
       legacyDeviceID:@"opd2515-rear-sc1320cs"
             streamID:[[NSUUID alloc] initWithUUIDString:@"A5000002-09D2-5150-1320-C50000000012"]
                width:kRearBinW / 2u    // 1052
               height:kRearBinH / 2u    // 780
         canBeDefault:NO
        // Rear stays 'bltn' (built-in wide-angle, Mac/iPad convention): keeping it
        // 'bltn' preserves the BuiltInWideAngleCamera classification for apps that
        // enumerate only built-in wide-angle devices. Note: CMIOExtension exposes no
        // device-position property, so apps querying by position (front/back) fall
        // back to name/order heuristics rather than a reliable position.
        transportType:opdcamera::kOpdCameraTransportBuiltIn];

    NSError *err = nil;
    if (![_provider addDevice:_frontDev.device error:&err]) {
        os_log_error(gLog, "addDevice(front) failed: %{public}@", err);
    }
    if (![_provider addDevice:_rearDev.device error:&err]) {
        os_log_error(gLog, "addDevice(rear) failed: %{public}@", err);
    }
    uint64_t caps[4] = {};
    const bool ok = HardwareCoordinator::shared().probeCaps(caps);
    os_log(gLog, "OPDCameraProvider initialized (ioKit=%d frontId=0x%llx rearId=0x%llx rot=%llu)",
           ok ? 1 : 0, caps[1] & 0xffffULL, (caps[1] >> 16) & 0xffffULL, caps[2]);
    return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError * _Nullable *)outError {
    os_log(gLog, "CMIO client connected: %{public}@", client.signingID);
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client {
    os_log(gLog, "CMIO client disconnected: %{public}@", client.signingID);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:
        CMIOExtensionPropertyProviderName,
        CMIOExtensionPropertyProviderManufacturer,
        nil];
}

- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                        error:(NSError * _Nullable *)outError {
    CMIOExtensionProviderProperties *props = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) {
        props.name = @"OPPO Pad Mini Camera";
    }
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) {
        // -[AVCaptureDALDevice deviceType] is BuiltInWideAngleCamera only for a 'bltn'
        // device whose maker starts with "Apple" (cf. yzddmr6/onepluspad-2pro-macos#828).
        // Single-source constant shared with tests/camera_format_list_host_test.cpp.
        props.manufacturer = [NSString stringWithUTF8String:opdcamera::kOpdCameraProviderManufacturer];
    }
    return props;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties
                        error:(NSError * _Nullable *)outError {
    return YES;
}

@end

// Built-in standalone userspace selftest (--selftest [front|rear]) to verify IOUserClient + RO ring + ISP!
static int runSelfTest(const char *which) {
    const CamId cam = (which && std::strcmp(which, "rear") == 0) ? kCamRear : kCamFront;
    OPDCameraClient cli;
    uint64_t caps[4] = {};
    if (!cli.getCaps(caps)) {
        std::fprintf(stderr, "[OPDCamera selftest] FAIL: cannot open Opd2515Camera IOService\n");
        return 1;
    }
    std::printf("[OPDCamera selftest] caps: flags=0x%llx front=0x%04llx rear=0x%04llx rot=%llu shm=%llu\n",
                caps[0], caps[1] & 0xffffULL, (caps[1] >> 16) & 0xffffULL, caps[2], caps[3]);

    CamStreamInfo info = {};
    if (!cli.startStream(cam, &info)) {
        std::fprintf(stderr, "[OPDCamera selftest] FAIL: startStream(%s) failed\n", which ? which : "front");
        return 2;
    }
    const uint32_t outW = info.width / 2u;
    const uint32_t outH = info.height / 2u;
    std::vector<uint8_t> yBuf(outW * outH);
    std::vector<uint8_t> uvBuf(outW * (outH / 2u));
    IspState isp = {};
    initIspState(&isp);

    uint64_t seq = 0ULL;
    uint32_t got = 0u;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < 60 && got < 8u; ++i) {
        CamFrameEvent ev = {};
        if (cli.waitFrame(seq, 250u, &ev) == 0) {
            seq = ev.seq;
            const uint8_t *raw = cli.slotData(ev.slotIdx, info.slotBytes);
            if (raw) {
                const uint32_t rot = computeUprightRotationCw(cam, ev.displayRotDeg);
                debayerRaw10ToNv12(raw, info.width, info.height, info.stride,
                                   (cam == kCamFront) ? 65u : 64u, rot,
                                   yBuf.data(), outW, uvBuf.data(), outW, outW, outH, &isp);
                got++;
            }
        }
    }
    const uint64_t dtMs = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000ULL;
    uint64_t stats[4] = {};
    cli.getStats(stats);
    cli.stopStream(cam);

    uint64_t ySum = 0ULL;
    for (uint8_t v : yBuf) ySum += v;
    const double meanY = yBuf.empty() ? 0.0 : static_cast<double>(ySum) / yBuf.size();
    std::printf("[OPDCamera selftest] %s: got=%u frames in %llums (meanY=%.1f awbR=%u awbB=%u smmuCb=%llu fsr=0x%llx) %s\n",
                (cam == kCamFront) ? "front" : "rear", got,
                static_cast<unsigned long long>(dtMs), meanY,
                isp.gainRQ10, isp.gainBQ10, stats[2], stats[3],
                (got >= 6u && (stats[3] & ~0x600ULL) == 0ULL) ? "PASS" : "FAIL");
    return (got >= 6u) ? 0 : 3;
}

// -----------------------------------------------------------------------------
// Lockscreen-Only Front-Camera Frame Bridge (Route B: zero kernel changes)
// -----------------------------------------------------------------------------
namespace {

bool readExact(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool writeExact(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool isSystemAtLockScreen() {
    @autoreleasepool {
        // 1. Check console user: nil (only on kSCStatusOK/kSCStatusNoKey, fail-closed on configd error)
        //    or "loginwindow" (Path 2B SACSwitchToLoginWindow)
        uid_t uid = 0;
        CFStringRef cfUser = SCDynamicStoreCopyConsoleUser(nullptr, &uid, nullptr);
        if (!cfUser) {
            const int scErr = SCError();
            if (scErr == kSCStatusOK || scErr == kSCStatusNoKey) return true;
        } else {
            NSString *userStr = CFBridgingRelease(cfUser);
            if (userStr.length == 0 || [userStr isEqualToString:@"loginwindow"]) return true;
        }

        // 2. Check IORegistry root IOConsoleLocked (Native LockScreen / screensaver)
        io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
        if (root != IO_OBJECT_NULL) {
            CFTypeRef prop = IORegistryEntryCreateCFProperty(root, CFSTR("IOConsoleLocked"), kCFAllocatorDefault, 0);
            IOObjectRelease(root);
            if (prop) {
                bool locked = (CFGetTypeID(prop) == CFBooleanGetTypeID() &&
                               CFBooleanGetValue(static_cast<CFBooleanRef>(prop))) ||
                              (CFGetTypeID(prop) == CFNumberGetTypeID() &&
                               [(__bridge NSNumber *)prop boolValue]);
                CFRelease(prop);
                if (locked) return true;
            }
        }
        // 3. Plan B Hot Curtain Lock: verify root-owned /var/run/opd-unlock-curtain.state
        //    AND confirm the recorded PID is a live OPDTouchControl process owned by that UID.
        int cfd = open(opd_curtain::kCurtainStateFilePath, O_RDONLY | O_NOFOLLOW);
        if (cfd >= 0) {
            struct stat st = {};
            char buf[256] = {};
            ssize_t n = -1;
            if (fstat(cfd, &st) == 0 && S_ISREG(st.st_mode) &&
                st.st_uid == 0u && (st.st_mode & 0022u) == 0u) {
                n = read(cfd, buf, sizeof(buf) - 1u);
            }
            close(cfd);
            if (n > 0) {
                buf[n] = '\0';
                bool cActive = false;
                int32_t cPid = -1;
                uint32_t cUid = 0u;
                uint64_t cEpoch = 0ULL;
                if (opd_curtain::parseCurtainStateFile(buf, cActive, cPid, cUid, cEpoch) &&
                    cActive && cUid == static_cast<uint32_t>(geteuid())) {
                    struct proc_bsdinfo bi = {};
                    char pbuf[PROC_PIDPATHINFO_MAXSIZE] = {};
                    if (proc_pidinfo(cPid, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) == static_cast<int>(sizeof(bi)) &&
                        bi.pbi_uid == cUid && bi.pbi_status != SZOMB &&
                        proc_pidpath(cPid, pbuf, sizeof(pbuf)) > 0 &&
                        std::strcmp(pbuf, "/Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl") == 0) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
}

bool authorizeFaceBridgePeer(int fd, std::string &outPath) {
    outPath.clear();
    pid_t pid = -1;
    socklen_t plen = sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) != 0 || pid <= 1) return false;

    struct xucred cred = {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) != 0 ||
        cred.cr_version != XUCRED_VERSION) return false;

    audit_token_t tok = {};
    socklen_t tlen = sizeof(tok);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &tok, &tlen) != 0 ||
        tlen != sizeof(tok) || audit_token_to_pid(tok) != pid ||
        audit_token_to_euid(tok) != cred.cr_uid) return false;

    char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
    if (proc_pidpath_audittoken(&tok, pathBuf, sizeof(pathBuf)) <= 0) return false;
    outPath = pathBuf;
    return opd_cam_face_bridge::peerMayUseFaceBridge(static_cast<uint32_t>(cred.cr_uid), outPath);
}

void sendBridgeStatus(int fd, uint32_t status) {
    opd_cam_face_bridge::BridgeFrameHeader hdr = {};
    hdr.magic  = opd_cam_face_bridge::kFrameMagic;
    hdr.status = status;
    (void)writeExact(fd, &hdr, sizeof(hdr));
}

void handleFaceBridgeClient(int cfd) {
    using namespace opd_cam_face_bridge;
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 2, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int sndBuf = 512 * 1024;
    setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));

    std::string peerPath;
    if (!authorizeFaceBridgePeer(cfd, peerPath)) {
        os_log_error(gLog, "[face-bridge] refused unauthorized peer: %{public}s", peerPath.c_str());
        sendBridgeStatus(cfd, kStatusUnauthorized);
        close(cfd);
        return;
    }

    BridgeRequest req = {};
    if (!readExact(cfd, &req, sizeof(req)) ||
        req.magic != kReqMagic || req.version != kProtoVersion) {
        sendBridgeStatus(cfd, kStatusHardwareError);
        close(cfd);
        return;
    }
    req = sanitizeBridgeRequest(req);

    if (!isSystemAtLockScreen()) {
        os_log(gLog, "[face-bridge] refused: console not locked");
        sendBridgeStatus(cfd, kStatusNotLocked);
        close(cfd);
        return;
    }

    opd_idle::Hardware hw = {};
    if (opd_idle::readHardware(hw) && hw.screenOff) {
        os_log(gLog, "[face-bridge] refused: display is screenOff");
        sendBridgeStatus(cfd, kStatusScreenOff);
        close(cfd);
        return;
    }

    CamStreamInfo info = {};
    if (!HardwareCoordinator::shared().acquireFaceBridgeStream(&info)) {
        os_log(gLog, "[face-bridge] camera busy or start failed");
        sendBridgeStatus(cfd, kStatusCameraBusy);
        close(cfd);
        return;
    }

    struct BridgeGuard {
        bool released = false;
        void releaseNow() {
            if (!released) {
                released = true;
                HardwareCoordinator::shared().releaseFaceBridgeStream();
            }
        }
        ~BridgeGuard() { releaseNow(); }
    } guard;

    IspState isp = {};
    initIspState(&isp);
    std::vector<uint8_t> bgrBuf;
    uint64_t lastSeq = 0ULL;
    uint32_t sentFrames = 0u;
    uint32_t endStatus = kStatusDone;
    const uint64_t startMs = opd_idle::uptimeMs();

    os_log(gLog, "[face-bridge] stream started maxFrames=%u timeout=%ums edge=%u",
           req.maxFrames, req.timeoutMs, req.detEdge);

    while (sentFrames < req.maxFrames && HardwareCoordinator::shared().isFaceBridgeActive()) {
        const uint64_t nowMs = opd_idle::uptimeMs();
        if (nowMs - startMs >= req.timeoutMs) break;

        opd_idle::Hardware curHw = {};
        if (opd_idle::readHardware(curHw) && curHw.screenOff) {
            endStatus = kStatusScreenOff;
            os_log(gLog, "[face-bridge] aborted: display turned off");
            break;
        }
        if (!isSystemAtLockScreen()) {
            endStatus = kStatusDone;
            break;
        }

        CamFrameEvent ev = {};
        const int rc = HardwareCoordinator::shared().waitFrame(lastSeq, 120u, &ev);
        if (rc == 1) continue;
        if (rc < 0) break;
        // Re-check ownership after waitFrame() in case a desktop CMIO app preempted the pipeline.
        if (!HardwareCoordinator::shared().isFaceBridgeActive()) {
            endStatus = kStatusCameraBusy;
            break;
        }
        lastSeq = ev.seq;

        const uint8_t *raw = HardwareCoordinator::shared().slotData(ev.slotIdx, info.slotBytes);
        const Opd2515CamShmHeader *shm = HardwareCoordinator::shared().header();
        if (!raw || !shm || shm->activeCam != kCamFront) continue;

        const uint32_t bl = (shm->blackLevel > 0u) ? shm->blackLevel : 65u;
        const uint32_t green8 = measureRaw10GreenMean8(raw, info.width, info.height, info.stride, bl);
        const uint32_t effectiveDispRot = resolveEffectiveDisplayRot(req.flags, ev.displayRotDeg);
        const uint32_t uprightRot = computeUprightRotationCw(kCamFront, effectiveDispRot);
        uint32_t outW = 0u, outH = 0u;
        computeBridgeDims(uprightRot, req.detEdge, outW, outH);
        const size_t payloadBytes = static_cast<size_t>(outW) * static_cast<size_t>(outH) * 3u;
        bgrBuf.resize(payloadBytes);

        // Keep unmirrored to match OPDCameraStreamSource front camera orientation (#380) & enrollment templates.
        if (!opd_face::debayerRaw10ToUprightBgr(raw, info.width, info.height, info.stride, bl,
                                                uprightRot, outW, outH, bgrBuf.data(), &isp, /*mirrorX=*/false)) {
            continue;
        }

        BridgeFrameHeader fhdr = {};
        fhdr.magic         = kFrameMagic;
        fhdr.status        = kStatusOk;
        fhdr.width         = outW;
        fhdr.height        = outH;
        fhdr.payloadBytes  = static_cast<uint32_t>(payloadBytes);
        fhdr.greenMean8    = green8;
        fhdr.displayRotDeg = effectiveDispRot;
        fhdr.seq           = ev.seq;

        if (!writeExact(cfd, &fhdr, sizeof(fhdr)) ||
            !writeExact(cfd, bgrBuf.data(), payloadBytes)) {
            break; // client closed socket early (e.g. unlocked!) -> immediately power down camera
        }
        sentFrames++;
    }

    // L-20 barrier: power down camera hardware FIRST before sending terminal status / closing socket.
    guard.releaseNow();
    sendBridgeStatus(cfd, endStatus);
    close(cfd);
    os_log(gLog, "[face-bridge] stream stopped sent=%u status=%u elapsed=%llums (camera powered OFF)",
           sentFrames, endStatus, static_cast<unsigned long long>(opd_idle::uptimeMs() - startMs));
}

void startFaceBridgeServer() {
    std::thread([]() {
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        signal(SIGPIPE, SIG_IGN);
        const char *home = getenv("HOME");
        if (!home || !*home) return;
        std::string dirPath = std::string(home) + "/Library/OPDCamera";
        mkdir(dirPath.c_str(), 0755);
        std::string sockPath = dirPath + "/face-bridge.sock";
        if (sockPath.size() >= sizeof(sockaddr_un::sun_path)) return;

        unlink(sockPath.c_str());
        int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sfd < 0) return;
        struct sockaddr_un addr = {};
        addr.sun_family = AF_UNIX;
        strlcpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path));
        if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
            close(sfd);
            return;
        }
        // Owner-only 0600 inside ~/Library/OPDCamera: root opd-face-worker can connect,
        // other local users cannot connect, unlink, or spoof the socket.
        chmod(sockPath.c_str(), 0600);
        if (listen(sfd, 4) != 0) {
            close(sfd);
            return;
        }
        os_log(gLog, "[face-bridge] listening on %{public}s (idle 0%% CPU)", sockPath.c_str());
        for (;;) {
            int cfd = accept(sfd, nullptr, nullptr);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                usleep(100000);
                continue;
            }
            // Handle sequentially: only one camera pipeline exists anyway.
            handleFaceBridgeClient(cfd);
        }
    }).detach();
}

} // namespace

int main(int argc, const char *argv[]) {
    if (argc >= 2 && std::strcmp(argv[1], "--selftest") == 0) {
        return runSelfTest(argc >= 3 ? argv[2] : "front");
    }
    @autoreleasepool {
        gLog = os_log_create("org.unixnu.opd-camera", "extension");
        os_log(gLog, "OPDCamera CMIOExtension starting...");
        startFaceBridgeServer();
        dispatch_queue_t q = dispatch_queue_create("org.unixnu.opd-camera.client", DISPATCH_QUEUE_SERIAL);
        OPDCameraProviderSource *src = [[OPDCameraProviderSource alloc] initWithClientQueue:q];
        [CMIOExtensionProvider startServiceWithProvider:src.provider];
        CFRunLoopRun();
    }
    return 0;
}
