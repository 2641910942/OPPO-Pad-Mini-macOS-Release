// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDUnlockMechanism.mm — Production macOS 27.3 AuthorizationPlugin for OPPO Pad Mini (OPD2515).
//
// Runs inside SecurityAgentHelper-arm64 (mechanism: OPDUnlockPlugin:pin, replacing loginwindow:login).
// Architecture empirically verified in Phase U1 on 26C5035r:
//   - Communicates with root LaunchDaemon opd-unlockd over /var/run/org.unixnu.opdunlock.sock
//   - Acquires direct touch mode via opd-unlockd (root kDevControl 0x27c6:0x9969) on Invoke,
//     and seamlessly restores trackpad mode on unlock/deactivate
//   - Renders fullscreen Liquid Glass NSWindow (canBecomeVisibleWithoutLogin=YES) supporting
//     4/6-digit PIN, 3x3 Pattern, and built-in Native Password + Touch QWERTY fallback
//   - Injects kAuthorizationEnvironmentUsername + kAuthorizationEnvironmentPassword into
//     AuthorizationContext and immediately wipes buffers with secureZero()
//   - Exposes OPDUnlockProvider callback abstraction for future Apple Watch BLE IRK proximity unlock

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#import <os/log.h>

#include <atomic>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <memory>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>

#include "OPDUnlockCore.h"
#include "OPDIdleDisplayStatus.h"
#include "Opd2515OrientProto.h"
#include "OPDUnlockBridge.h"
#include "../../OPDFace/OPDFaceCore.h"

using namespace opd_unlock;

namespace {

static constexpr const char *kDaemonSockPath = "/var/run/org.unixnu.opdunlock.sock";

void pluginLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pluginLog(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "[OPDUnlockPlugin] %{public}s", msg);
}

bool daemonRpcWithTimeout(const std::string &reqJson, std::string &respJson, int timeoutSec) {
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { timeoutSec, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) {
            secureZeroString(line);
            close(fd);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    secureZeroString(line);

    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 16384) break;
    }
    secureZero(buf, sizeof(buf));
    close(fd);
    return !respJson.empty();
}

bool daemonRpc(const std::string &reqJson, std::string &respJson) {
    return daemonRpcWithTimeout(reqJson, respJson, 4);
}

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);

CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    static SLSSetDisplayRotationFn fn = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = reinterpret_cast<SLSSetDisplayRotationFn>(dlsym(h, "SLSSetDisplayRotation"));
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(d, deg);
}

uint32_t readLiveDisplayRotationDeg(CGDirectDisplayID d) {
    return normalizeDisplayRotationDeg(static_cast<int>(llround(CGDisplayRotation(d))));
}

void snapshotLiveScaleMilliAndHz(CGDirectDisplayID d, uint32_t *outScaleMilli, double *outHz) {
    if (outScaleMilli) *outScaleMilli = 0u;
    if (outHz) *outHz = 0.0;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    double hz = CGDisplayModeGetRefreshRate(cur);
    CGDisplayModeRelease(cur);
    size_t shortSide = (w < h) ? w : h;
    if (outScaleMilli && shortSide > 0u) {
        double eff = 1680.0 / static_cast<double>(shortSide);
        *outScaleMilli = clampDisplayScaleMilli(static_cast<uint32_t>(llround(eff * 1000.0)));
    }
    if (outHz) *outHz = (hz > 0.0 && isfinite(hz)) ? hz : 0.0;
}

uint32_t readLiveEffectiveScaleMilli(CGDirectDisplayID d) {
    uint32_t scaleMilli = 0u;
    snapshotLiveScaleMilliAndHz(d, &scaleMilli, nullptr);
    return scaleMilli;
}

void applyHiDPIScaleForSession(CGDirectDisplayID d, uint32_t targetScaleMilli, double targetHz) {
    if (targetScaleMilli < 1000u) return;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    double curHz = CGDisplayModeGetRefreshRate(cur);
    bool landscape = (cw > ch);
    CGDisplayModeRelease(cur);

    double desiredHz = (targetHz > 0.0 && isfinite(targetHz))
        ? targetHz
        : ((curHz > 0.0 && isfinite(curHz)) ? curHz : 0.0);

    double targetEff = static_cast<double>(targetScaleMilli) / 1000.0;
    size_t shortTarget = static_cast<size_t>(llround(1680.0 / targetEff));
    size_t longTarget  = static_cast<size_t>(llround(2520.0 / targetEff));
    size_t tw = landscape ? longTarget : shortTarget;
    size_t th = landscape ? shortTarget : longTarget;
    if (cw == tw && ch == th &&
        (targetHz <= 0.0 || !isfinite(targetHz) ||
         (curHz > 0.0 && isfinite(curHz) && fabs(curHz - targetHz) <= 0.5))) {
        return;
    }

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) return;

    CGDisplayModeRef best = nullptr;
    double bestDiff = 1e9;
    double bestHzDiff = 1e9;
    double bestHz = -1.0;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef m = reinterpret_cast<CGDisplayModeRef>(
            const_cast<void *>(CFArrayGetValueAtIndex(modes, i)));
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        if (pw != w * 2u) continue;
        if ((landscape && w <= h) || (!landscape && h <= w)) continue;
        double diff = fabs(static_cast<double>(w) - static_cast<double>(tw)) +
                      fabs(static_cast<double>(h) - static_cast<double>(th));
        double hz = CGDisplayModeGetRefreshRate(m);
        double hzDiff = (desiredHz > 0.0) ? fabs(hz - desiredHz) : 0.0;
        bool better = false;
        if (!best || diff < bestDiff - 0.01) {
            better = true;
        } else if (fabs(diff - bestDiff) <= 0.01) {
            if (desiredHz > 0.0) {
                if (hzDiff < bestHzDiff - 0.01 ||
                    (fabs(hzDiff - bestHzDiff) <= 0.01 && hz > bestHz)) {
                    better = true;
                }
            } else if (hz > bestHz) {
                better = true;
            }
        }
        if (better) {
            bestDiff = diff;
            bestHzDiff = hzDiff;
            bestHz = hz;
            best = m;
        }
    }
    if (best && bestDiff <= 4.0) {
        CGDisplayConfigRef cfg = nullptr;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            CGConfigureDisplayWithDisplayMode(cfg, d, best, nullptr);
            CGError err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            pluginLog("Align HiDPI mode %zux%zu @ %.1f Hz (target=%u/1000) -> err=%d",
                      CGDisplayModeGetWidth(best), CGDisplayModeGetHeight(best),
                      CGDisplayModeGetRefreshRate(best),
                      targetScaleMilli, static_cast<int>(err));
        }
    }
    CFRelease(modes);
}

CGDirectDisplayID resolveBuiltinDisplayID(void) {
    CGDirectDisplayID ids[16] = {};
    uint32_t count = 0u;
    const CGDirectDisplayID mainId = CGMainDisplayID();
    if (CGGetOnlineDisplayList(16u, ids, &count) != kCGErrorSuccess || count == 0u) {
        return mainId;
    }
    std::vector<opd2515_orient::OnlineDisplayInfo> list;
    list.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
        CGDirectDisplayID d = ids[i];
        opd2515_orient::OnlineDisplayInfo info = {};
        info.displayId        = static_cast<uint32_t>(d);
        info.isBuiltin        = CGDisplayIsBuiltin(d) ? true : false;
        info.isMain           = (d == mainId);
        info.isInMirrorSet    = CGDisplayIsInMirrorSet(d) ? true : false;
        info.mirrorsDisplayId = static_cast<uint32_t>(CGDisplayMirrorsDisplay(d));
        info.rotationDeg      = opd2515_orient::normalizeDisplayRotDeg(static_cast<int32_t>(llround(CGDisplayRotation(d))));
        uint32_t curW = static_cast<uint32_t>(CGDisplayPixelsWide(d));
        uint32_t curH = static_cast<uint32_t>(CGDisplayPixelsHigh(d));
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d);
        if (mode) {
            const size_t pw = CGDisplayModeGetPixelWidth(mode);
            const size_t ph = CGDisplayModeGetPixelHeight(mode);
            if (pw > 0u && ph > 0u) {
                curW = static_cast<uint32_t>(pw);
                curH = static_cast<uint32_t>(ph);
            }
            CGDisplayModeRelease(mode);
        }
        opd2515_orient::unrotateDisplayDims(curW, curH, info.rotationDeg, &info.nativeWidth, &info.nativeHeight);
        list.push_back(info);
    }
    return static_cast<CGDirectDisplayID>(
        opd2515_orient::selectBuiltinDisplayId(list.data(), list.size(), static_cast<uint32_t>(mainId)));
}

NSRect currentBuiltinDisplayFrame(void) {
    CGDirectDisplayID d = resolveBuiltinDisplayID();
    for (NSScreen *scr in [NSScreen screens]) {
        NSNumber *num = scr.deviceDescription[@"NSScreenNumber"];
        if (num && num.unsignedIntValue == static_cast<uint32_t>(d)) {
            return scr.frame;
        }
    }
    CGRect b = CGDisplayBounds(d);
    if (b.size.width > 1.0 && b.size.height > 1.0) {
        return NSMakeRect(b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];
    return scr ? scr.frame : NSMakeRect(0, 0, 672, 1008);
}

} // namespace

// Window subclass that accepts key/touch focus cleanly on the pre-login console
@interface OPDUnlockWindow : NSWindow
@end
@implementation OPDUnlockWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

// Future-proof unlock provider protocol (PIN / Pattern / Native / Apple Watch BLE IRK)
@protocol OPDUnlockProvider <NSObject>
@property (nonatomic, readonly) NSString *providerName;
- (void)startWithUnlockHandler:(void (^)(NSString *username, NSString *password))handler;
- (void)stop;
@end

struct OPDUnlockPluginCtx {
    const AuthorizationCallbacks *callbacks;
};

struct OPDUnlockMechCtx {
    OPDUnlockPluginCtx *plugin;
    AuthorizationEngineRef engine;
    char mechId[64];
    OPDUnlockWindow * __strong window;
    id __strong screenObserver;
    id __strong wakeObserver;
    id __strong sleepObserver;
    OPDUnlockFaceStateSink __strong faceStateSink;
    std::shared_ptr<std::atomic<bool>> alive;
    std::atomic<bool> completed{false};
    std::atomic<bool> deactivated{false};
    std::atomic<bool> touchAcquired{false};
    bool faceEnabled;
    bool faceEnrolled;
    bool faceRamArmed;
    bool faceAssetsReady;
    std::atomic<bool> faceScanInProgress{false};
    uint64_t faceScanGen = 0ULL;
    opd_unlock::PendingFaceUnlockHold pendingFaceHold;
    uint64_t pendingFaceGen = 0ULL;
    opd_face::FaceWakePolicy faceWakePolicy;
    DisplayAlignState targetDisplayState;
    uint32_t realignRetries;
    uint32_t scaleRealignRetries;
    std::vector<id<OPDUnlockProvider>> extraProviders;
};

static std::shared_ptr<std::string> makeSecureSecretPtr(std::string &&secret) {
    auto *p = new std::string(std::move(secret));
    return std::shared_ptr<std::string>(p, [](std::string *s) {
        if (s) {
            secureZeroString(*s);
            delete s;
        }
    });
}

static void cancelFaceScanAsync(OPDUnlockMechCtx *m) {
    if (!m) return;
    if (!m->faceScanInProgress.load(std::memory_order_acquire)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string resp;
        daemonRpcWithTimeout("{\"cmd\":\"cancel_face\"}", resp, 2);
    });
}

static void pushFaceState(OPDUnlockMechCtx *m, NSString *state, NSString *msg) {
    if (!m) return;
    OPDUnlockFaceStateSink sink = m->faceStateSink;
    if (!sink) return;
    if ([NSThread isMainThread]) {
        sink(state, msg);
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            sink(state, msg);
        });
    }
}

static void completeUnlock(OPDUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag);

static void clearPendingFaceHoldOnMain(OPDUnlockMechCtx *m, bool resetUiToIdle) {
    if (!m) return;
    const bool wasArmed = m->pendingFaceHold.isArmed();
    m->pendingFaceHold.clear();
    m->pendingFaceGen++;
    if (resetUiToIdle && wasArmed &&
        !m->completed.load(std::memory_order_acquire) &&
        !m->deactivated.load(std::memory_order_acquire)) {
        pushFaceState(m, @"idle", @"轻点刷脸");
    }
}

static void startFaceScanOnMain(OPDUnlockMechCtx *m, const char *reason) {
    if (!m || !m->alive || !m->alive->load(std::memory_order_acquire) ||
        m->completed.load(std::memory_order_acquire) ||
        m->deactivated.load(std::memory_order_acquire)) return;
    if (!m->faceEnabled || !m->faceEnrolled || !m->faceRamArmed || !m->faceAssetsReady) return;
    if (m->pendingFaceHold.isValid(opd_idle::uptimeMs())) return; // already verified, waiting for swipe-up
    bool expected = false;
    if (!m->faceScanInProgress.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    const uint64_t myScanGen = ++m->faceScanGen;
    const uint32_t liveDispRot = readLiveDisplayRotationDeg(resolveBuiltinDisplayID());
    pushFaceState(m, @"scanning", @"正在识别面容...");
    pluginLog("Face scan started (reason=%s dispRot=%u)", reason, liveDispRot);

    std::shared_ptr<std::atomic<bool>> alive = m->alive;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (!alive->load(std::memory_order_acquire)) return;
        std::string resp;
        std::string req = "{\"cmd\":\"verify_face\",\"displayRotDeg\":" + std::to_string(liveDispRot) + "}";
        bool rpcOk = daemonRpcWithTimeout(req, resp, 8);

        bool ok = false;
        bool stillArmed = true;
        std::string errCode = rpcOk ? "timeout" : "daemon_unreachable";
        std::string user = "macos";
        std::string pass;
        if (rpcOk) {
            (void)json_detail::findJsonBool(resp, "ok", ok);
            (void)json_detail::findJsonString(resp, "error", errCode);
            (void)json_detail::findJsonString(resp, "username", user);
            (void)json_detail::findJsonString(resp, "password", pass);
            (void)json_detail::findJsonBool(resp, "faceRamArmed", stillArmed);
        }
        secureZeroString(resp);

        auto secretPass = makeSecureSecretPtr(std::move(pass));
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!alive->load(std::memory_order_acquire)) return;
            m->faceScanInProgress.store(false, std::memory_order_release);
            if (m->completed.load(std::memory_order_acquire) ||
                m->deactivated.load(std::memory_order_acquire)) return;
            // Reject stale/cancelled scan results or results arriving after display turned off!
            opd_idle::Hardware hwNow = {};
            const bool screenNowOff = opd_idle::readHardware(hwNow) && (hwNow.screenOff != 0u);
            if (myScanGen != m->faceScanGen || screenNowOff) {
                pluginLog("Face scan result discarded (stale=%d screenOff=%d)",
                          (myScanGen != m->faceScanGen) ? 1 : 0, screenNowOff ? 1 : 0);
                if (screenNowOff) {
                    clearPendingFaceHoldOnMain(m, false);
                    pushFaceState(m, @"idle", @"轻点刷脸");
                }
                return;
            }
            if (ok && secretPass && !secretPass->empty()) {
                // iOS Face ID UX: hold verified credentials securely in RAM and wait for upward swipe.
                // Auto-expire after 30s or immediately on display sleep / PIN entry / teardown.
                const uint64_t nowMs = opd_idle::uptimeMs();
                m->pendingFaceHold.arm(user, std::move(*secretPass), nowMs);
                const uint64_t myGen = ++m->pendingFaceGen;
                pushFaceState(m, @"verified", @"已识别面容 · 向上轻扫以解锁");
                pluginLog("Face verified OK (iOS swipe-to-open ready, auto-expire=30s)");

                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                             static_cast<int64_t>(opd_unlock::kPendingFaceSwipeTimeoutMs) *
                                                 static_cast<int64_t>(NSEC_PER_MSEC)),
                               dispatch_get_main_queue(), ^{
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (m->pendingFaceGen == myGen &&
                        !m->completed.load(std::memory_order_acquire) &&
                        !m->deactivated.load(std::memory_order_acquire)) {
                        pluginLog("Pending face unlock expired after 30s without swipe");
                        clearPendingFaceHoldOnMain(m, true);
                    }
                });
            } else {
                if (errCode == "system_password_changed") {
                    m->faceRamArmed = false;
                    pushFaceState(m, @"need_pin", @"系统密码已变更，请输入系统登录密码");
                } else if (!stillArmed || errCode == "face_requires_pin_first") {
                    m->faceRamArmed = false;
                    pushFaceState(m, @"need_pin", @"需输入 PIN 以重新启用面容");
                } else if (errCode == "locked_out") {
                    pushFaceState(m, @"need_pin", @"已锁定，请稍后或输 PIN");
                } else if (errCode == "screen_off" || errCode == "cancelled") {
                    pushFaceState(m, @"idle", @"轻点刷脸");
                } else if (errCode == "spoof") {
                    pushFaceState(m, @"spoof", @"未通过活体检测，请输 PIN");
                } else if (errCode == "bridge_unavailable" || errCode == "camera_busy" ||
                           errCode == "bridge_untrusted_server") {
                    pushFaceState(m, @"unavailable", @"摄像头暂不可用，请输 PIN");
                } else {
                    pushFaceState(m, @"failed", @"未能识别，轻点重试");
                }
            }
        });
    });
}

static void evaluateFaceWakeOnMain(OPDUnlockMechCtx *m, const char *source) {
    if (!m || !m->alive || !m->alive->load(std::memory_order_acquire) ||
        m->completed.load(std::memory_order_acquire) ||
        m->deactivated.load(std::memory_order_acquire)) return;
    const bool ready = m->faceEnabled && m->faceEnrolled && m->faceRamArmed && m->faceAssetsReady;
    opd_idle::Hardware hw = {};
    const bool hwOk = opd_idle::readHardware(hw);
    const bool isOff = hwOk ? (hw.screenOff != 0u) : false;

    // Display turned off while waiting for swipe or scanning -> invalidate scan gen & wipe secret.
    if (isOff) {
        m->faceScanGen++;
        clearPendingFaceHoldOnMain(m, true);
    }

    opd_face::FaceWakeObservation obs;
    obs.nowMs          = opd_idle::uptimeMs();
    obs.hwValid        = hwOk;
    obs.screenOff      = isOff;
    obs.hwEpoch        = hwOk ? hw.epoch : 0ULL;
    obs.faceReady      = ready;
    obs.scanInProgress = m->faceScanInProgress.load(std::memory_order_acquire) ||
                         m->pendingFaceHold.isValid(obs.nowMs);

    const auto act = m->faceWakePolicy.evaluate(obs);
    if (!ready) {
        if (m->faceEnabled && m->faceEnrolled && !m->faceRamArmed) {
            pushFaceState(m, @"need_pin", @"开机后需先输入 PIN");
        }
        return;
    }
    if (act == opd_face::FaceWakeAction::AbortActiveScan) {
        pluginLog("Face scan aborted on screenOff (src=%s)", source);
        cancelFaceScanAsync(m);
        clearPendingFaceHoldOnMain(m, false);
        pushFaceState(m, @"idle", @"轻点刷脸");
    } else if (act == opd_face::FaceWakeAction::StartAutoScan) {
        startFaceScanOnMain(m, source);
    }
}

static void releaseTouchAsync(OPDUnlockMechCtx *m) {
    if (!m) return;
    if (!m->touchAcquired.exchange(false, std::memory_order_acq_rel)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string resp;
        daemonRpc("{\"cmd\":\"touch_release\"}", resp);
    });
}

static void teardownUnlockWindow(OPDUnlockMechCtx *m) {
    if (!m) return;
    void (^closeBlock)(void) = ^{
        OPDUnlockWindow *win = m->window;
        id obs = m->screenObserver;
        id wakeObs = m->wakeObserver;
        id sleepObs = m->sleepObserver;
        m->window = nil;
        m->screenObserver = nil;
        m->wakeObserver = nil;
        m->sleepObserver = nil;
        m->faceStateSink = nil;
        clearPendingFaceHoldOnMain(m, false);
        if (obs) {
            [[NSNotificationCenter defaultCenter] removeObserver:obs];
        }
        if (wakeObs) {
            [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:wakeObs];
        }
        if (sleepObs) {
            [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:sleepObs];
        }
        if (win) {
            [win orderOut:nil];
            [win close];
        }
    };
    if ([NSThread isMainThread]) {
        closeBlock();
    } else {
        dispatch_async(dispatch_get_main_queue(), closeBlock);
    }
}

static void completeUnlock(OPDUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag) {
    if (!m || m->completed.exchange(true, std::memory_order_acq_rel)) {
        secureZeroString(password);
        return;
    }
    m->pendingFaceHold.clear();
    m->pendingFaceGen++;
    m->faceScanGen++;
    cancelFaceScanAsync(m);

    for (auto &prov : m->extraProviders) {
        [prov stop];
    }
    m->extraProviders.clear();

    // Release touch mode asynchronously so main-thread SetResult(Allow) never blocks on daemon mutex.
    releaseTouchAsync(m);

    // Keep the fullscreen frosted-wallpaper window visible showing the "已解锁，正在进入桌面..."
    // state during the ~0.5s authd handoff; opdMechDestroy/opdMechDeactivate immediately orderOut+close it.

    AuthorizationValue uv = { username.size() + 1, const_cast<char *>(username.c_str()) };
    AuthorizationValue pv = { password.size() + 1, const_cast<char *>(password.c_str()) };
    OSStatus rcU = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uv);
    OSStatus rcP = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pv);

    // Immediately erase decrypted password from heap before returning to authd
    secureZeroString(password);

    pluginLog("Unlock completed via provider=%s user=%s setUserRc=%d setPassRc=%d",
              providerTag, username.c_str(), (int)rcU, (int)rcP);
    m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
}

static OSStatus opdMechInvoke(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("INVOKE mech=%s pid=%d uid=%u", m->mechId, getpid(), getuid());

    // 0. Dev cold-boot auto-login fast path: active ONLY when boot-arg autologin=1 AND
    //    macOS native autoLoginUser + /etc/kcpassword are enabled, and strictly once per cold boot.
    //    Subsequent power-button locks (SACSwitchToLoginWindow) / logouts still show PIN/Pattern UI.
    {
        // Fast UFS 4.0 QD=16 cold boots can launch SecurityAgentHelper ~0.5-1.5s before launchd finishes
        // starting opd-unlockd; retry RPC briefly (up to 4s) until the daemon answers, with 0ms wait when ready.
        std::string autoResp;
        bool rpcOk = false;
        for (int attempt = 0; attempt < 40; ++attempt) {
            if (access(kDaemonSockPath, F_OK) == 0 &&
                daemonRpc("{\"cmd\":\"try_boot_autologin\"}", autoResp)) {
                rpcOk = true;
                break;
            }
            usleep(100000);
        }
        if (rpcOk) {
            bool ok = false;
            std::string user, pass;
            (void)json_detail::findJsonBool(autoResp, "ok", ok);
            (void)json_detail::findJsonString(autoResp, "username", user);
            (void)json_detail::findJsonString(autoResp, "password", pass);
            secureZeroString(autoResp);
            if (ok && !user.empty() && !pass.empty()) {
                completeUnlock(m, user, pass, "boot_autologin");
                return noErr;
            }
            secureZeroString(pass);
        }
    }

    // 1. Acquire direct touch mode (switches trackpad -> touch inside root opd-unlockd)
    std::string acqResp;
    if (daemonRpc("{\"cmd\":\"touch_acquire\"}", acqResp)) {
        m->touchAcquired.store(true, std::memory_order_release);
        pluginLog("touch_acquire OK: %s", acqResp.c_str());
    } else {
        pluginLog("touch_acquire skipped (daemon unreachable)");
    }

    // 2. Fetch initial status JSON (fallback to safe native password JSON if daemon unreachable)
    std::string statusResp;
    if (!daemonRpc("{\"cmd\":\"status\"}", statusResp)) {
        statusResp = "{\"ok\":false,\"vaultPresent\":false,\"vaultCorrupt\":true,\"username\":\"macos\",\"pinEnabled\":false,\"pinLength\":4,\"patternEnabled\":false,\"defaultMode\":\"pin\",\"handedness\":\"center\",\"hidePattern\":false,\"failCount\":0,\"cooldownRemaining\":0,\"triesUntilNextLock\":0,\"forceNativePassword\":true}";
        pluginLog("daemon status unreachable -> forcing native password fallback");
    }

    // Parse persisted desktop display alignment state (strictly aligns lockscreen to last desktop orientation)
    DisplayAlignState savedDisplay;
    {
        bool hasDisp = false;
        uint64_t rot = 0, sc = 2500;
        bool autoRot = true, locked = false, dynVol = true;
        if (json_detail::findJsonBool(statusResp, "displayStatePresent", hasDisp) && hasDisp) {
            (void)json_detail::findJsonU64(statusResp, "displayRotationDeg", rot);
            (void)json_detail::findJsonU64(statusResp, "displayScaleMilli", sc);
            (void)json_detail::findJsonBool(statusResp, "autoRotateEnable", autoRot);
            (void)json_detail::findJsonBool(statusResp, "rotationLocked", locked);
            (void)json_detail::findJsonBool(statusResp, "dynamicVolumeKeys", dynVol);
            savedDisplay.hasSaved          = true;
            savedDisplay.rotationDeg       = normalizeDisplayRotationDeg(static_cast<int>(rot));
            savedDisplay.scaleMilli        = clampDisplayScaleMilli(static_cast<uint32_t>(sc));
            savedDisplay.autoRotateEnable  = autoRot;
            savedDisplay.rotationLocked    = locked;
            savedDisplay.dynamicVolumeKeys = dynVol;
        }
    }
    m->targetDisplayState = savedDisplay;
    m->realignRetries = 0u;
    m->scaleRealignRetries = 0u;

    // Parse Face Unlock status & arm sleep/wake low-power policy
    m->faceEnabled = false;
    m->faceEnrolled = false;
    m->faceRamArmed = false;
    m->faceAssetsReady = false;
    m->faceScanInProgress.store(false, std::memory_order_release);
    (void)json_detail::findJsonBool(statusResp, "faceEnabled", m->faceEnabled);
    (void)json_detail::findJsonBool(statusResp, "faceEnrolled", m->faceEnrolled);
    (void)json_detail::findJsonBool(statusResp, "faceRamArmed", m->faceRamArmed);
    (void)json_detail::findJsonBool(statusResp, "faceAssetsReady", m->faceAssetsReady);
    {
        opd_idle::Hardware hw = {};
        const bool hwOk = opd_idle::readHardware(hw);
        m->faceWakePolicy.onLockScreenInvoked(opd_idle::uptimeMs(), hwOk,
                                              hwOk ? (hw.screenOff != 0u) : false,
                                              hwOk ? hw.epoch : 0ULL);
    }

    NSString *initialJson = [NSString stringWithUTF8String:statusResp.c_str()] ?: @"{}";
    std::shared_ptr<std::atomic<bool>> invokeAlive = m->alive;

    dispatch_async(dispatch_get_main_queue(), ^{
        if (!invokeAlive->load(std::memory_order_acquire) || m->completed.load(std::memory_order_acquire)) return;
        // 3. Strictly align loginwindow built-in display rotation & HiDPI scale to the pre-shutdown/pre-lock
        //    desktop orientation BEFORE creating OPDUnlockWindow so the very first frame is aligned.
        CGDirectDisplayID mainDisp = resolveBuiltinDisplayID();
        uint32_t liveDeg = readLiveDisplayRotationDeg(mainDisp);
        uint32_t liveScaleMilli = 0u;
        double savedHz = 0.0;
        snapshotLiveScaleMilliAndHz(mainDisp, &liveScaleMilli, &savedHz);
        uint32_t targetDeg = computeLockscreenTargetRotation(savedDisplay, static_cast<int>(liveDeg));
        uint32_t targetScaleMilli = computeLockscreenTargetScaleMilli(savedDisplay, liveScaleMilli);

        if (savedDisplay.hasSaved) {
            bool rotated = false;
            if (targetDeg != liveDeg) {
                CGError rotErr = callSLSSetDisplayRotation(mainDisp, targetDeg);
                uint32_t afterDeg = readLiveDisplayRotationDeg(mainDisp);
                pluginLog("Align display rotation: %u -> %u deg (err=%d after=%u)",
                          liveDeg, targetDeg, static_cast<int>(rotErr), afterDeg);
                if (rotErr == 1014) {
                    // WindowServer blocks SLSSetDisplayRotation on loginwindow sessions;
                    // pre-login alignment is driven by system DisplaySets synced by opd-unlockd.
                    m->realignRetries = 2u;
                }
                rotated = (rotErr == kCGErrorSuccess);
                liveDeg = afterDeg;
            }
            uint32_t curScaleMilli = 0u;
            double curHz = 0.0;
            snapshotLiveScaleMilliAndHz(mainDisp, &curScaleMilli, &curHz);
            int32_t scaleDiff = static_cast<int32_t>(curScaleMilli) - static_cast<int32_t>(targetScaleMilli);
            bool hzDropped = rotated && savedHz > 0.0 && (curHz <= 0.0 || fabs(curHz - savedHz) > 0.5);
            if (targetScaleMilli >= 1000u && (scaleDiff > 25 || scaleDiff < -25 || hzDropped)) {
                applyHiDPIScaleForSession(mainDisp, targetScaleMilli, savedHz);
            }
            // Keep kernel Opd2515DisplayRotation + dynamic volume keys aligned during lockscreen
            uint32_t kernelRot = liveDeg;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                daemonRpc("{\"cmd\":\"apply_kernel_rot\",\"rotationDeg\":" +
                          std::to_string(kernelRot) + "}", resp);
            });
        }

        NSRect scrFrame = currentBuiltinDisplayFrame();
        NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];

        OPDUnlockWindow *win = [[OPDUnlockWindow alloc]
            initWithContentRect:scrFrame
                      styleMask:NSWindowStyleMaskBorderless
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor blackColor];
        win.opaque = YES;
        win.hasShadow = NO;
        win.releasedWhenClosed = NO;
        win.level = NSScreenSaverWindowLevel + 10;
        win.canBecomeVisibleWithoutLogin = YES;
        win.hidesOnDeactivate = NO;
        win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorStationary |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary;

        std::shared_ptr<std::atomic<bool>> verifyAlive = m->alive;
        auto makeVerifyBlock = ^(const char *rpcCmd, const char *providerTag) {
            return ^(NSString *secret, OPDUnlockVerifyCallback done) {
                std::string secStr = secret ? [secret UTF8String] : "";
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    if (!verifyAlive->load(std::memory_order_acquire)) return;
                    std::string req = std::string("{\"cmd\":\"") + rpcCmd +
                                      "\",\"secret\":\"" + json_detail::escape(secStr) + "\"}";
                    std::string sCopy = secStr;
                    secureZeroString(sCopy);

                    std::string resp;
                    bool rpcOk = daemonRpc(req, resp);
                    secureZeroString(req);

                    bool ok = false;
                    std::string errCode = "daemon_unreachable";
                    std::string user = "macos";
                    std::string pass;
                    uint64_t failCnt = 0, cdRem = 0, triesLeft = 0;
                    bool forceNative = !rpcOk;

                    if (rpcOk) {
                        (void)json_detail::findJsonBool(resp, "ok", ok);
                        (void)json_detail::findJsonString(resp, "error", errCode);
                        (void)json_detail::findJsonString(resp, "username", user);
                        (void)json_detail::findJsonString(resp, "password", pass);
                        (void)json_detail::findJsonU64(resp, "failCount", failCnt);
                        (void)json_detail::findJsonU64(resp, "cooldownRemaining", cdRem);
                        (void)json_detail::findJsonU64(resp, "triesUntilNextLock", triesLeft);
                        (void)json_detail::findJsonBool(resp, "forceNativePassword", forceNative);
                    }
                    secureZeroString(resp);

                    if (ok && !pass.empty()) {
                        auto passPtr = makeSecureSecretPtr(std::move(pass));
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (!verifyAlive->load(std::memory_order_acquire)) return;
                            if (done) done(YES, nil, 0, 0, 5, NO);
                            std::string pLocal = passPtr ? *passPtr : std::string();
                            completeUnlock(m, user, pLocal, providerTag);
                        });
                    } else {
                        secureZeroString(pass);
                        NSString *nsErr = [NSString stringWithUTF8String:errCode.c_str()];
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (!verifyAlive->load(std::memory_order_acquire)) return;
                            if (done) {
                                done(NO, nsErr,
                                     static_cast<uint32_t>(failCnt),
                                     static_cast<uint32_t>(cdRem),
                                     static_cast<uint32_t>(triesLeft),
                                     forceNative ? YES : NO);
                            }
                        });
                    }
                });
            };
        };

        auto onVerifyPin = makeVerifyBlock("verify_pin", "pin");
        auto onVerifyPattern = makeVerifyBlock("verify_pattern", "pattern");

        auto onVerifyNative = ^(NSString *username, NSString *password, OPDUnlockVerifyCallback done) {
            std::string uStr = (username && username.length > 0) ? [username UTF8String] : "macos";
            std::string pStr = password ? [password UTF8String] : "";
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                if (!verifyAlive->load(std::memory_order_acquire)) return;
                std::string req = "{\"cmd\":\"verify_native\",\"username\":\"" +
                                  json_detail::escape(uStr) + "\",\"password\":\"" +
                                  json_detail::escape(pStr) + "\"}";
                std::string resp;
                bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "ok", ok);
                }
                secureZeroString(resp);

                // Even if opd-unlockd is dead, allow direct credential handoff to builtin:authenticate
                // so a crashed daemon can NEVER lock the user out!
                if (ok || !rpcOk) {
                    auto passPtr = makeSecureSecretPtr(std::string(pStr));
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (!verifyAlive->load(std::memory_order_acquire)) return;
                        if (done) done(YES, nil, 0, 0, 5, NO);
                        std::string pPass = passPtr ? *passPtr : std::string();
                        completeUnlock(m, uStr, pPass, rpcOk ? "native_password" : "native_direct_fallback");
                    });
                } else {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (!verifyAlive->load(std::memory_order_acquire)) return;
                        if (done) done(NO, @"wrong_password", 0, 0, 0, YES);
                    });
                }
            });
        };

        auto onUpdatePrefs = ^(NSString *defaultMode, NSString *handedness, BOOL hidePattern) {
            std::string dm = defaultMode ? [defaultMode UTF8String] : "pin";
            std::string hd = handedness ? [handedness UTF8String] : "center";
            bool hp = hidePattern ? true : false;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string req = "{\"cmd\":\"set_prefs\",\"defaultMode\":\"" +
                                  json_detail::escape(dm) + "\",\"handedness\":\"" +
                                  json_detail::escape(hd) + "\",\"hidePattern\":" +
                                  (hp ? "true" : "false") + "}";
                std::string resp;
                daemonRpc(req, resp);
            });
        };

        auto onFetchStatus = ^(OPDUnlockStatusCallback done) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                if (!daemonRpc("{\"cmd\":\"status\"}", resp)) resp = "{}";
                NSString *ns = [NSString stringWithUTF8String:resp.c_str()] ?: @"{}";
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (done) done(ns);
                });
            });
        };

        std::shared_ptr<std::atomic<bool>> mechAlive = m->alive;
        auto onFaceBind = ^(OPDUnlockFaceStateSink sink) {
            if (!mechAlive->load(std::memory_order_acquire)) return;
            m->faceStateSink = sink;
            if (!m->faceEnabled || !m->faceEnrolled) {
                pushFaceState(m, @"hidden", nil);
            } else if (!m->faceAssetsReady) {
                pushFaceState(m, @"unavailable", @"面容组件未就绪");
            } else if (!m->faceRamArmed) {
                pushFaceState(m, @"need_pin", @"开机后需先输入 PIN");
            } else {
                pushFaceState(m, @"idle", @"准备识别面容");
                // Re-check after initial 380ms power-key lock grace window (0 camera power-up if screen turned off!)
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 380LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                    if (!mechAlive->load(std::memory_order_acquire)) return;
                    evaluateFaceWakeOnMain(m, "initial_grace");
                });
            }
        };

        auto onFaceRetry = ^{
            if (!mechAlive->load(std::memory_order_acquire) || m->completed.load(std::memory_order_acquire)) return;
            opd_idle::Hardware hw = {};
            const bool hwOk = opd_idle::readHardware(hw);
            const bool off = hwOk ? (hw.screenOff != 0u) : false;
            const bool ready = m->faceEnabled && m->faceEnrolled && m->faceRamArmed && m->faceAssetsReady;
            if (m->faceWakePolicy.canManualRetry(opd_idle::uptimeMs(), off, ready,
                                                 m->faceScanInProgress.load(std::memory_order_acquire))) {
                startFaceScanOnMain(m, "manual_tap");
            }
        };

        auto onFaceSwipeUnlock = ^{
            if (!mechAlive->load(std::memory_order_acquire) || m->completed.load(std::memory_order_acquire)) return;
            std::string user, pass;
            if (m->pendingFaceHold.consume(opd_idle::uptimeMs(), user, pass)) {
                m->pendingFaceGen++;
                pushFaceState(m, @"unlocked", @"正在进入桌面...");
                completeUnlock(m, user, pass, "face_swipe");
            } else {
                // Expired right before swipe -> return to idle so user can tap retry or enter PIN
                pushFaceState(m, @"idle", @"已过期，轻点重新刷脸");
            }
        };

        auto onFaceHeartbeat = ^{
            if (!mechAlive->load(std::memory_order_acquire)) return;
            // Reuses the existing 1Hz lockscreen clock tick (zero extra timers; frozen in sleep)
            evaluateFaceWakeOnMain(m, "clock_1hz");
        };

        auto onFaceCancel = ^{
            if (!mechAlive->load(std::memory_order_acquire)) return;
            m->faceScanGen++;
            cancelFaceScanAsync(m);
            clearPendingFaceHoldOnMain(m, false);
        };

        NSView *rootView = OPDCreateUnlockRootView(
            initialJson, onVerifyPin, onVerifyPattern, onVerifyNative, onUpdatePrefs, onFetchStatus,
            onFaceBind, onFaceRetry, onFaceSwipeUnlock, onFaceHeartbeat, onFaceCancel);
        rootView.frame = NSMakeRect(0, 0, scrFrame.size.width, scrFrame.size.height);
        rootView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        win.contentView = rootView;
        m->window = win;

        // Event-driven display sleep/wake observers (zero high-frequency polling)
        m->wakeObserver = [[[NSWorkspace sharedWorkspace] notificationCenter]
            addObserverForName:NSWorkspaceScreensDidWakeNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (!mechAlive->load(std::memory_order_acquire)) return;
            evaluateFaceWakeOnMain(m, "screens_did_wake");
        }];
        m->sleepObserver = [[[NSWorkspace sharedWorkspace] notificationCenter]
            addObserverForName:NSWorkspaceScreensDidSleepNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (!mechAlive->load(std::memory_order_acquire)) return;
            m->faceScanGen++;
            m->faceWakePolicy.onScreenSleep();
            clearPendingFaceHoldOnMain(m, true);
            if (!m->completed.load(std::memory_order_acquire) &&
                m->faceScanInProgress.load(std::memory_order_acquire)) {
                pluginLog("Face scan aborted on NSWorkspaceScreensDidSleep");
                cancelFaceScanAsync(m);
                pushFaceState(m, @"idle", @"轻点刷脸");
            }
        }];

        // Track display scale & rotation parameter updates (and guard against late loginwindow reset)
        __weak OPDUnlockWindow *weakWin = win;
        m->screenObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationDidChangeScreenParametersNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (!mechAlive->load(std::memory_order_acquire)) return;
            OPDUnlockWindow *w = weakWin;
            if (!w || m->completed.load(std::memory_order_acquire)) return;
            CGDirectDisplayID d = resolveBuiltinDisplayID();
            uint32_t curDeg = readLiveDisplayRotationDeg(d);
            double savedHz = 0.0;
            snapshotLiveScaleMilliAndHz(d, nullptr, &savedHz);
            bool rotated = false;
            if (m->targetDisplayState.hasSaved && m->realignRetries < 2u) {
                uint32_t wantDeg = normalizeDisplayRotationDeg(static_cast<int>(m->targetDisplayState.rotationDeg));
                if (curDeg != wantDeg) {
                    m->realignRetries++;
                    CGError err = callSLSSetDisplayRotation(d, wantDeg);
                    pluginLog("Re-aligned display after screen-param drift: %u -> %u deg (err=%d try=%u)",
                              curDeg, wantDeg, static_cast<int>(err), m->realignRetries);
                    if (err == 1014) {
                        m->realignRetries = 2u;
                    }
                    rotated = (err == kCGErrorSuccess);
                    curDeg = readLiveDisplayRotationDeg(d);
                }
            }
            if (m->targetDisplayState.hasSaved &&
                m->targetDisplayState.scaleMilli >= 1000u &&
                m->scaleRealignRetries < 2u) {
                uint32_t curScaleMilli = 0u;
                double curHz = 0.0;
                snapshotLiveScaleMilliAndHz(d, &curScaleMilli, &curHz);
                int32_t scaleDiff = static_cast<int32_t>(curScaleMilli) -
                                    static_cast<int32_t>(m->targetDisplayState.scaleMilli);
                bool hzDropped = rotated && savedHz > 0.0 && (curHz <= 0.0 || fabs(curHz - savedHz) > 0.5);
                if (scaleDiff > 25 || scaleDiff < -25 || hzDropped) {
                    m->scaleRealignRetries++;
                    applyHiDPIScaleForSession(d, m->targetDisplayState.scaleMilli, savedHz);
                }
            }
            NSRect f = currentBuiltinDisplayFrame();
            [w setFrame:f display:YES];
            w.contentView.frame = NSMakeRect(0, 0, f.size.width, f.size.height);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                daemonRpc("{\"cmd\":\"apply_kernel_rot\",\"rotationDeg\":" +
                          std::to_string(curDeg) + "}", resp);
            });
        }];

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];

        pluginLog("UI SHOWN scr=%s rot=%u effScale=%u backing=%.2f saved=%d",
                  [NSStringFromRect(scrFrame) UTF8String],
                  readLiveDisplayRotationDeg(mainDisp),
                  readLiveEffectiveScaleMilli(mainDisp),
                  scr ? (double)scr.backingScaleFactor : 2.0,
                  savedDisplay.hasSaved ? 1 : 0);
    });

    return errAuthorizationSuccess;
}

static OSStatus opdMechDeactivate(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("DEACTIVATE mech=%s", m->mechId);
    m->deactivated.store(true, std::memory_order_release);
    cancelFaceScanAsync(m);
    dispatch_async(dispatch_get_main_queue(), ^{
        m->faceScanGen++;
        releaseTouchAsync(m);
        teardownUnlockWindow(m);
        m->plugin->callbacks->DidDeactivate(m->engine);
    });
    return errAuthorizationSuccess;
}

static OSStatus opdMechDestroy(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("DESTROY mech=%s", m->mechId);
    if (m->alive) m->alive->store(false, std::memory_order_release);
    cancelFaceScanAsync(m);
    releaseTouchAsync(m);
    // Critical: on Allow, authd invokes Destroy directly without Deactivate.
    // Explicitly orderOut + close the window so AppKit/WindowServer do not keep
    // the NSScreenSaverWindowLevel+10 window covering the desktop until SecurityAgent exits (~11s).
    teardownUnlockWindow(m);
    // Defer delete onto main queue after any already-enqueued main-queue UI blocks drain
    // with alive == false, guaranteeing zero use-after-free.
    dispatch_async(dispatch_get_main_queue(), ^{
        delete m;
    });
    return errAuthorizationSuccess;
}

static OSStatus opdMechCreate(AuthorizationPluginRef inPlugin,
                              AuthorizationEngineRef inEngine,
                              AuthorizationMechanismId mechanismId,
                              AuthorizationMechanismRef *outMechanism) {
    OPDUnlockMechCtx *m = new OPDUnlockMechCtx();
    m->plugin = static_cast<OPDUnlockPluginCtx *>(inPlugin);
    m->engine = inEngine;
    m->alive = std::make_shared<std::atomic<bool>>(true);
    m->completed.store(false, std::memory_order_relaxed);
    m->touchAcquired.store(false, std::memory_order_relaxed);
    m->faceEnabled = false;
    m->faceEnrolled = false;
    m->faceRamArmed = false;
    m->faceAssetsReady = false;
    m->faceScanInProgress.store(false, std::memory_order_relaxed);
    strlcpy(m->mechId, mechanismId ? mechanismId : "", sizeof(m->mechId));
    *outMechanism = m;
    return errAuthorizationSuccess;
}

static OSStatus opdPluginDestroy(AuthorizationPluginRef inPlugin) {
    delete static_cast<OPDUnlockPluginCtx *>(inPlugin);
    return errAuthorizationSuccess;
}

static AuthorizationPluginInterface gOpdPluginInterface = {
    kAuthorizationPluginInterfaceVersion,
    opdPluginDestroy,
    opdMechCreate,
    opdMechInvoke,
    opdMechDeactivate,
    opdMechDestroy,
};

extern "C" OSStatus AuthorizationPluginCreate(
    const AuthorizationCallbacks *callbacks,
    AuthorizationPluginRef *outPlugin,
    const AuthorizationPluginInterface **outPluginInterface)
{
    OPDUnlockPluginCtx *p = new OPDUnlockPluginCtx();
    p->callbacks = callbacks;
    *outPlugin = p;
    *outPluginInterface = &gOpdPluginInterface;
    pluginLog("AuthorizationPluginCreate OK callbacksVer=%u", (unsigned)callbacks->version);
    return errAuthorizationSuccess;
}
