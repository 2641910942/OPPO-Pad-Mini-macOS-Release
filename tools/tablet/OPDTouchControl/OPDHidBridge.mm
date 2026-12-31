// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDHidBridge — Zero-TCC IOKit HID Feature Report (0x27c6:0x9969, Vendor 0xFF00)
// + IORegistry Interest Notification + macOS Trackpad Settings bidirectional sync.
// Shares Opd2515TouchGesture.h directly with the kernel driver (Opd2515TouchHid.cpp).

#import "OPDHidBridge.h"
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOKit/hid/IOHIDManager.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/message.h>

#include <dlfcn.h>
#include <math.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <string>
#include <vector>
#include "Opd2515TouchGesture.h"
#include "Opd2515KbdProto.h"
#include "Opd2515OrientProto.h"
#include "OPDUnlockCore.h"
#include "OPDIdleDisplayStatus.h"
#include <notify.h>

void OPDObserveIdleLock(void (^handler)(void)) {
    static dispatch_once_t once;
    static int token;
    dispatch_once(&once, ^{
        notify_register_dispatch(opd_idle::kNotification, &token,
            dispatch_queue_create("org.unixnu.opdtouch.idle-lock", DISPATCH_QUEUE_SERIAL),
            ^(int) { handler(); });
    });
}

BOOL OPDIdleLockIsCurrent(NSDictionary *intent) {
    using namespace opd_idle;
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    Hardware hw{};
    uint64_t idle = 0;
    const bool sessionReady =
        [session[@"kCGSSessionAuditIDKey"] isEqual:intent[@"audit"]] &&
        [session[@"kCGSSessionOnConsoleKey"] boolValue] &&
        [session[@"kCGSessionLoginDoneKey"] boolValue] &&
        ![session[@"CGSSessionScreenIsLocked"] boolValue];
    if (!sessionReady || !readHardware(hw)) return NO;
    const bool graceExpired = [intent[@"graceExpired"] boolValue];
    const bool idleOk = graceExpired ? true : readIdle(idle);
    const LockIntentValidation v{
        hw,
        [intent[@"seq"] unsignedLongLongValue],
        [intent[@"modeToken"] unsignedLongLongValue],
        [intent[@"epoch"] unsignedLongLongValue],
        [intent[@"activity"] unsignedLongLongValue],
        uptimeMs(),
        idle,
        graceExpired,
        idleOk,
        sessionReady,
    };
    return validateIdleLockIntent(v) ? YES : NO;
}

@interface OPDLockScreenSpaceController ()
@property (nonatomic, strong) id space;
@end

@implementation OPDLockScreenSpaceController

- (nullable instancetype)initWithUUID:(NSString *)uuid {
    self = [super init];
    if (!self) return nil;

    void *framework = dlopen(
        "/System/Library/PrivateFrameworks/AccessibilitySupport.framework/Versions/A/Frameworks/AccessibilityVisuals.framework/AccessibilityVisuals",
        RTLD_LAZY);
    if (!framework) return nil;

    Class mutableSpaceClass = NSClassFromString(@"AXVMutableWindowSpace");
    SEL spaceWithUUID = sel_registerName("spaceWithUUID:");
    // Verify every private selector before messaging it: a missing selector must
    // fail cleanly instead of raising an unrecognized-selector exception.
    if (!mutableSpaceClass || ![mutableSpaceClass respondsToSelector:spaceWithUUID]) return nil;
    id space = ((id (*)(id, SEL, id))objc_msgSend)(mutableSpaceClass, spaceWithUUID, uuid);
    if (!space) return nil;

    SEL setLevel = sel_registerName("setLevel:");
    SEL setAutoRise = sel_registerName("setAutomaticallyRiseToVoiceOverLevelInLockScreen:");
    SEL show = sel_registerName("show");
    if (![space respondsToSelector:setLevel] ||
        ![space respondsToSelector:setAutoRise] ||
        ![space respondsToSelector:show]) return nil;
    @try {
        ((void (*)(id, SEL, unsigned long long))objc_msgSend)(space, setLevel, 6ULL);
        ((void (*)(id, SEL, BOOL))objc_msgSend)(space, setAutoRise, YES);
        ((void (*)(id, SEL))objc_msgSend)(space, show);
    } @catch (NSException *exception) {
        NSLog(@"[kbd-lock-space] space setup failed: %s",
              exception.reason.UTF8String ?: "unknown");
        return nil;
    }
    self.space = space;
    return self;
}

- (nullable NSWindow *)makeWindowWithContentRect:(NSRect)rect {
    Class windowClass = NSClassFromString(@"AXVWindow");
    if (!windowClass || ![windowClass isSubclassOfClass:[NSWindow class]]) return nil;
    NSWindow *window = (NSWindow *)[[windowClass alloc]
        initWithContentRect:rect
                  styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                    backing:NSBackingStoreBuffered
                      defer:NO];
    window.canBecomeVisibleWithoutLogin = YES;
    window.hidesOnDeactivate = NO;
    return window;
}

- (BOOL)opdAttachPanel:(NSWindow *)window {
    if (!self.space || !window) return NO;
    SEL addWindow = sel_registerName("addWindow:");
    SEL show = sel_registerName("show");
    SEL removeWindow = sel_registerName("removeWindow:");
    if (![self.space respondsToSelector:addWindow] || ![window respondsToSelector:show]) return NO;
    @try {
        ((void (*)(id, SEL, id))objc_msgSend)(self.space, addWindow, window);
        ((void (*)(id, SEL))objc_msgSend)(window, show);
        return YES;
    } @catch (NSException *exception) {
        // A throw after addWindow: leaves the window registered in the space;
        // roll back so a later retry does not double-add.
        @try {
            if ([self.space respondsToSelector:removeWindow]) {
                ((void (*)(id, SEL, id))objc_msgSend)(self.space, removeWindow, window);
            }
        } @catch (NSException *ignored) {}
        NSLog(@"[kbd-lock-space] addWindow failed: %s",
              exception.reason.UTF8String ?: "unknown");
        return NO;
    }
}

- (void)opdDetachPanel:(NSWindow *)window {
    if (!self.space || !window) return;
    @try {
        SEL removeWindow = sel_registerName("removeWindow:");
        if ([self.space respondsToSelector:removeWindow]) {
            ((void (*)(id, SEL, id))objc_msgSend)(self.space, removeWindow, window);
        }
        SEL hide = sel_registerName("hide");
        if ([window respondsToSelector:hide]) {
            ((void (*)(id, SEL))objc_msgSend)(window, hide);
        }
    } @catch (NSException *exception) {
        NSLog(@"[kbd-lock-space] removeWindow failed: %s",
              exception.reason.UTF8String ?: "unknown");
    }
}

@end

extern "C" void opd_reload_control_center(void);

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);
static CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    static SLSSetDisplayRotationFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = (SLSSetDisplayRotationFn)dlsym(h, "SLSSetDisplayRotation");
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(d, deg);
}

static void snapshotDisplayScaleAndHz(CGDirectDisplayID d, double *outEff, double *outHz) {
    if (outEff) *outEff = 0.0;
    if (outHz) *outHz = 0.0;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    double hz = CGDisplayModeGetRefreshRate(cur);
    CGDisplayModeRelease(cur);
    size_t shortSide = w < h ? w : h;
    if (outEff) *outEff = shortSide ? (1680.0 / (double)shortSide) : 0.0;
    if (outHz) *outHz = (hz > 0.0 && isfinite(hz)) ? hz : 0.0;
}

static double currentEffectiveScale(CGDirectDisplayID d) {
    double eff = 0.0;
    snapshotDisplayScaleAndHz(d, &eff, NULL);
    return eff;
}

static void preserveHiDPIScale(CGDirectDisplayID d, double targetEff, double targetHz) {
    if (targetEff <= 0.5) return;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    double curHz = CGDisplayModeGetRefreshRate(cur);
    BOOL landscape = (cw > ch);
    CGDisplayModeRelease(cur);

    double desiredHz = (targetHz > 0.0 && isfinite(targetHz))
        ? targetHz
        : ((curHz > 0.0 && isfinite(curHz)) ? curHz : 0.0);

    size_t shortTarget = (size_t)llround(1680.0 / targetEff);
    size_t longTarget  = (size_t)llround(2520.0 / targetEff);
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

    CGDisplayModeRef best = NULL;
    double bestDiff = 1e9;
    double bestHzDiff = 1e9;
    double bestHz = -1.0;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        if (pw != w * 2) continue;
        if ((landscape && w <= h) || (!landscape && h <= w)) continue;
        double diff = fabs((double)w - (double)tw) + fabs((double)h - (double)th);
        double hz = CGDisplayModeGetRefreshRate(m);
        double hzDiff = (desiredHz > 0.0) ? fabs(hz - desiredHz) : 0.0;
        BOOL better = NO;
        if (!best || diff < bestDiff - 0.01) {
            better = YES;
        } else if (fabs(diff - bestDiff) <= 0.01) {
            if (desiredHz > 0.0) {
                if (hzDiff < bestHzDiff - 0.01 ||
                    (fabs(hzDiff - bestHzDiff) <= 0.01 && hz > bestHz)) {
                    better = YES;
                }
            } else if (hz > bestHz) {
                better = YES;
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
        CGDisplayConfigRef cfg = NULL;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL);
            CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently);
        }
    }
    CFRelease(modes);
}

static uint32_t readCurrentEffectiveScaleMilli(CGDirectDisplayID d) {
    double eff = currentEffectiveScale(d);
    if (eff <= 0.5) return 0u;
    return opd_unlock::clampDisplayScaleMilli((uint32_t)llround(eff * 1000.0));
}

static constexpr const char *kUnlockDaemonSockPath = "/var/run/org.unixnu.opdunlock.sock";

static bool unlockDaemonRpc(const std::string &reqJson, std::string &respJson) {
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kUnlockDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) { close(fd); return false; }
        off += static_cast<size_t>(w);
    }
    char buf[2048];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 8192) break;
    }
    close(fd);
    return !respJson.empty();
}

typedef CFUUIDRef (*CGDisplayCreateUUIDFromDisplayIDFn)(CGDirectDisplayID display);

static std::vector<opd2515_orient::OnlineDisplayInfo> collectOnlineDisplays(void) {
    std::vector<opd2515_orient::OnlineDisplayInfo> out;
    CGDirectDisplayID ids[16] = {};
    uint32_t count = 0u;
    if (CGGetOnlineDisplayList(16u, ids, &count) != kCGErrorSuccess || count == 0u) {
        return out;
    }
    const CGDirectDisplayID mainId = CGMainDisplayID();
    out.reserve(count);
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
        out.push_back(info);
    }
    return out;
}

static CGDirectDisplayID resolveBuiltinDisplayID(void) {
    const auto list = collectOnlineDisplays();
    return static_cast<CGDirectDisplayID>(
        opd2515_orient::selectBuiltinDisplayId(list.data(), list.size(), static_cast<uint32_t>(CGMainDisplayID())));
}

static std::string copyBuiltinDisplayUuid(CGDirectDisplayID builtinId) {
    static CGDisplayCreateUUIDFromDisplayIDFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/Frameworks/ColorSync.framework/ColorSync", RTLD_LAZY);
        if (h) fn = (CGDisplayCreateUUIDFromDisplayIDFn)dlsym(h, "CGDisplayCreateUUIDFromDisplayID");
        if (!fn) fn = (CGDisplayCreateUUIDFromDisplayIDFn)dlsym(RTLD_DEFAULT, "CGDisplayCreateUUIDFromDisplayID");
    });
    if (fn && builtinId != kCGNullDirectDisplay) {
        CFUUIDRef uuid = fn(builtinId);
        if (uuid) {
            CFStringRef s = CFUUIDCreateString(kCFAllocatorDefault, uuid);
            CFRelease(uuid);
            if (s) {
                char buf[96] = {};
                if (CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8) && buf[0] != '\0') {
                    CFRelease(s);
                    return std::string(buf);
                }
                CFRelease(s);
            }
        }
    }
    // Fallback: query non-external NativeLegacyDisplay IOMFBUUID directly from IORegistry
    CFMutableDictionaryRef match = IOServiceMatching("NativeLegacyDisplay");
    if (!match) return {};
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) return {};
    std::string out;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFTypeRef extRef = IORegistryEntryCreateCFProperty(svc, CFSTR("external"), kCFAllocatorDefault, 0);
        BOOL isExt = (extRef && CFGetTypeID(extRef) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)extRef));
        if (extRef) CFRelease(extRef);
        if (!isExt) {
            CFTypeRef uRef = IORegistryEntryCreateCFProperty(svc, CFSTR("IOMFBUUID"), kCFAllocatorDefault, 0);
            if (uRef && CFGetTypeID(uRef) == CFStringGetTypeID()) {
                char buf[96] = {};
                if (CFStringGetCString((CFStringRef)uRef, buf, sizeof(buf), kCFStringEncodingUTF8) && buf[0] != '\0') {
                    out = buf;
                }
            }
            if (uRef) CFRelease(uRef);
            IOObjectRelease(svc);
            if (!out.empty()) break;
        } else {
            IOObjectRelease(svc);
        }
    }
    IOObjectRelease(iter);
    return out;
}

static void guardExternalDisplaysAfterRotation(uint32_t tabletTargetDeg,
                                               const std::vector<opd2515_orient::OnlineDisplayInfo> &beforeList) {
    const auto afterList = collectOnlineDisplays();
    const uint32_t builtinId = opd2515_orient::selectBuiltinDisplayId(
        afterList.data(), afterList.size(), static_cast<uint32_t>(CGMainDisplayID()));
    for (const auto &ext : afterList) {
        if (!opd2515_orient::isExternalOnlineDisplay(ext, builtinId)) continue;
        uint32_t prevDeg = ext.rotationDeg;
        for (const auto &b : beforeList) {
            if (b.displayId == ext.displayId) {
                prevDeg = b.rotationDeg;
                break;
            }
        }
        const auto plan = opd2515_orient::planExternalDisplayPostRotation(tabletTargetDeg, ext, prevDeg, builtinId);
        if (plan.shouldApply) {
            (void)callSLSSetDisplayRotation(static_cast<CGDirectDisplayID>(ext.displayId), plan.targetDeg);
        }
    }
}

static int32_t readCurrentDisplayRotationDeg(void) {
    double r = CGDisplayRotation(resolveBuiltinDisplayID());
    return (int32_t)opd2515_kbd::normalizeRotationDeg((int)llround(r));
}

static BOOL isSessionOnConsole(void) {
    NSDictionary *sess = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    if (!sess) return YES;
    NSNumber *onCon = sess[(__bridge NSString *)kCGSessionOnConsoleKey];
    if (!onCon) return YES;
    return onCon.boolValue;
}

typedef void (*CoreDockSendNotifFn)(CFStringRef notification, void *unused);
static void sendCoreDockNotification(CFStringRef notif) {
    static CoreDockSendNotifFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
        if (h) fn = (CoreDockSendNotifFn)dlsym(h, "CoreDockSendNotification");
    });
    if (fn && notif) fn(notif, NULL);
}

static NSString *const kDomainApp        = @"org.unixnu.OPDTouchControl";
static NSString *const kDomainMultitouch = @"com.apple.AppleMultitouchTrackpad";
static NSString *const kNotifSetMode        = @"org.unixnu.opdtouch.SetMode";
static NSString *const kNotifTogglePanel    = @"org.unixnu.opdtouch.TogglePanel";
static NSString *const kNotifSetRotation    = @"org.unixnu.opdtouch.SetRotation";
static NSString *const kNotifToggleRotLock  = @"org.unixnu.opdtouch.ToggleRotationLock";
static NSString *const kNotifSetAutoRotate  = @"org.unixnu.opdtouch.SetAutoRotate";
static NSString *const kNotifSetDynVol      = @"org.unixnu.opdtouch.SetDynamicVolume";
static NSString *const kNotifSetRotAnim     = @"org.unixnu.opdtouch.SetRotationAnimation";
static NSString *const kNotifSetRotHUD      = @"org.unixnu.opdtouch.SetRotationHUD";
static NSString *const kNotifOrientDidChg   = @"org.unixnu.opdtouch.OrientationDidChange";
static NSString *const kStateFilePath       = @"/tmp/opd2515_touch_mode.txt";
static NSString *const kControlStatePath    = @"/tmp/opd2515_control_state.json";
static NSString *const kNotifControlAction  = @"org.unixnu.opdtouch.ControlAction";
static NSString *const kRotStateFilePath    = @"/tmp/opd2515_display_rot.txt";

@implementation OPDTouchBridge {
    IOHIDManagerRef       _hidMgr;
    IOHIDManagerRef       _touchMgr;
    uint32_t              _prevTouchMask;
    double                _lastTouchNormX;
    double                _lastTouchNormY;
    IOHIDDeviceRef        _ctrlDev;
    IOHIDManagerRef       _extKbdMgr;
    NSMutableSet<NSValue *> *_extKbdSet;
    IONotificationPortRef _notifyPort;
    io_object_t           _interestNotif;
    io_service_t          _ctrlService;
    NSTimer              *_pollTimer;

    uint32_t _mode;
    uint32_t _modeSeq;
    opd2515_touch::KernelGestureActionSeqTracker _actionSeqTracker;
    int32_t  _imuOrient;
    uint32_t _imuOrientSeq;
    int32_t  _displayRotDeg;
    uint32_t _displayScaleMilli;
    BOOL     _hasExternalDisplay;
    int32_t  _externalDisplayRotDeg;
    dispatch_queue_t _displaySyncQueue;
    dispatch_queue_t _hidIoQueue;
    BOOL     _rotationAnimation;
    BOOL     _rotationHUD;
    BOOL     _rotationInFlight;
    uint64_t _rotationGen;
    opd2515_orient::AutoRotateDeferral _autoRotateDeferral;
    NSTimer *_autoRotateTimer;
    BOOL     _hidConnected;
    // Last ID-7 direct-touch Feature reports, replayed once the HID control device
    // attaches. At boot the lock-screen toggle publishes its touch rect before
    // 0x27c6:0x9969 enumerates; without replay the report is dropped and the
    // toggle is visible but untouchable until some later relayout re-publishes it.
    BOOL     _hasDirectRectPrimary;
    uint8_t  _directRectPrimary[opd2515_kbd::kKbdInjectReportLen];
    BOOL     _hasDirectRectSecondary;
    uint8_t  _directRectSecondary[opd2515_kbd::kKbdInjectReportLen];
    BOOL     _curtainLockActive;
    BOOL     _hasExternalHardwareKeyboard;
    BOOL     _suppressPrefLoop;
    opd2515_touch::GestureConfig _cfg;
}

static void onServiceInterest(void *refcon, io_service_t service, uint32_t messageType, void *messageArgument) {
    (void)service; (void)messageArgument;
    if (messageType == kIOMessageServicePropertyChange) {
        OPDTouchBridge *self = (__bridge OPDTouchBridge *)refcon;
        dispatch_async(dispatch_get_main_queue(), ^{
            [self handleKernelModePropertyChange];
        });
    }
}

static void onHidDeviceMatched(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    [self attachControlDevice:dev];
}

static void onHidDeviceRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (self->_ctrlDev == dev) {
        self->_ctrlDev = NULL;
        self->_hidConnected = NO;
        [self notifyStateChanged];
    }
}

static BOOL isSelfVirtualKeyboard(IOHIDDeviceRef dev) {
    if (!dev) return YES;
    CFTypeRef vidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDVendorIDKey));
    CFTypeRef pidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductIDKey));
    int vid = 0, pid = 0;
    if (vidRef && CFGetTypeID(vidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)vidRef, kCFNumberIntType, &vid);
    if (pidRef && CFGetTypeID(pidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)pidRef, kCFNumberIntType, &pid);
    if (vid == 0x0627 && pid == 0x0001) return YES;
    // Exclude OPPO Pencil 3 BLE HOGP descriptor (F21 double-tap button, not a typing keyboard).
    if (vid == 0x00d2 && pid == 0x0580) return YES;
    CFTypeRef prodRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey));
    if (prodRef && CFGetTypeID(prodRef) == CFStringGetTypeID()) {
        if (CFStringCompare((CFStringRef)prodRef, CFSTR("OPD2515 Virtual Keyboard"), 0) == kCFCompareEqualTo) {
            return YES;
        }
        CFRange penRange = CFStringFind((CFStringRef)prodRef, CFSTR("OPPO Pencil"), kCFCompareCaseInsensitive);
        if (penRange.location != kCFNotFound) {
            return YES;
        }
    }
    return NO;
}

static void onExtKbdMatched(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self || isSelfVirtualKeyboard(dev)) return;
    [self handleExternalKeyboardDevice:dev added:YES];
}

static void onExtKbdRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self) return;
    [self handleExternalKeyboardDevice:dev added:NO];
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _mode = opd2515_touch::kModeTouch;
        _modeSeq = 0;
        _imuOrient = -1;
        _imuOrientSeq = 0;
        _displayRotDeg = 0;
        _displayScaleMilli = 0u;
        _displaySyncQueue = dispatch_queue_create("org.unixnu.opdtouch.displaysync", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_attr_t hiAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _hidIoQueue = dispatch_queue_create("org.unixnu.opdtouch.hidio", hiAttr);
        _rotationAnimation = NO;
        _rotationHUD = NO;
        _rotationInFlight = NO;
        opd2515_orient::autoRotateDeferralInit(_autoRotateDeferral);
        _cfg = opd2515_touch::defaultGestureConfig();
        _extKbdSet = [NSMutableSet set];
    }
    return self;
}

- (void)start {
    [self loadMacOSTrackpadPreferencesIntoCfg];
    _displayRotDeg = readCurrentDisplayRotationDeg();
    _cfg.displayRotation = (uint8_t)((_displayRotDeg / 90) & 3);
    [self setupIOKitBridge];
    [self setupExternalKeyboardMonitor];
    [self setupDistributedNotifications];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChanged:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];
    [[[NSWorkspace sharedWorkspace] notificationCenter] addObserver:self
                                                           selector:@selector(onSessionDidBecomeActive:)
                                                               name:NSWorkspaceSessionDidBecomeActiveNotification
                                                             object:nil];
    [self pullFromKernelNotify:NO];
    [self pushConfigToKernelWithMode:0];
    [self clearAllKeys];
    [self clearDirectTouchRect];
    [self setCurtainLockActive:NO];
    [self writeSharedModeState];
    [self writeSharedRotationState];
    [self reconcileDisplayStateFromUnlockDaemon];
    [self checkKernelOrientPropertyAnimated:NO];
    _displayScaleMilli = readCurrentEffectiveScaleMilli(resolveBuiltinDisplayID());
    [self refreshExternalDisplaySummary];
    [self syncDisplayStateToUnlockDaemon];
    [self notifyStateChanged];

    __weak __typeof__(self) weakSelf = self;
    _pollTimer = [NSTimer scheduledTimerWithTimeInterval:2.0 repeats:YES block:^(NSTimer * _Nonnull t) {
        (void)t;
        OPDTouchBridge *s = weakSelf;
        if (!s) return;
        if (!s->_hidConnected) [s reconnectIOKitIfNeeded];
        [s pollKernelModeAndPrefsLight];
    }];
}

- (void)stop {
    _rotationGen++;
    [self clearDeferredAutoRotation];
    opd2515_orient::autoRotateClearLiftHistory(_autoRotateDeferral);
    _rotationInFlight = NO;
    _prevTouchMask = 0u;
    [self clearAllKeys];
    [self clearDirectTouchRect];
    [self setCurtainLockActive:NO];
    [_pollTimer invalidate];
    _pollTimer = nil;
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
    [[NSDistributedNotificationCenter defaultCenter] removeObserver:self];
    if (_interestNotif) { IOObjectRelease(_interestNotif); _interestNotif = 0; }
    if (_ctrlService)   { IOObjectRelease(_ctrlService); _ctrlService = 0; }
    if (_notifyPort)    { IONotificationPortDestroy(_notifyPort); _notifyPort = NULL; }
    if (_extKbdMgr)     { IOHIDManagerClose(_extKbdMgr, kIOHIDOptionsTypeNone); CFRelease(_extKbdMgr); _extKbdMgr = NULL; }
    [_extKbdSet removeAllObjects];
    if (_touchMgr)      { IOHIDManagerClose(_touchMgr, kIOHIDOptionsTypeNone); CFRelease(_touchMgr); _touchMgr = NULL; }
    if (_hidMgr)        { IOHIDManagerClose(_hidMgr, kIOHIDOptionsTypeNone); CFRelease(_hidMgr); _hidMgr = NULL; }
}

- (void)refreshNow {
    [self loadMacOSTrackpadPreferencesIntoCfg];
    [self pullFromKernelNotify:NO];
    [self notifyStateChanged];
}

// -----------------------------------------------------------------------------
// Property accessors
// -----------------------------------------------------------------------------
- (uint32_t)mode                { return _mode; }
- (uint32_t)modeSeq             { return _modeSeq; }
- (BOOL)hidConnected            { return _hidConnected; }
- (BOOL)hasExternalHardwareKeyboard { return _hasExternalHardwareKeyboard; }
- (double)trackingScale         { return opd2515_touch::gainQ4ToMacosTrackingScale(opd2515_touch::encodeGainQ4(_cfg)); }
- (double)gainMultiplier        { return (double)opd2515_touch::encodeGainQ4(_cfg) / 16.0; }
- (double)scrollScale           { return opd2515_touch::scrollStepPxToMacosScrollScale((uint8_t)_cfg.scrollStepPx); }
- (int32_t)scrollStepPx         { return _cfg.scrollStepPx; }
- (BOOL)naturalScroll           { return _cfg.naturalScroll; }
- (BOOL)tapToClick              { return _cfg.enableTapToClick; }
- (BOOL)twoFingerRightClick     { return _cfg.enableTwoFingerRightClick; }
- (BOOL)tapDrag                 { return _cfg.enableTapDrag; }
- (BOOL)inertiaScroll           { return _cfg.enableInertiaScroll; }
- (BOOL)threeFingerVert         { return _cfg.enableThreeFingerVert; }
- (BOOL)threeFingerHoriz        { return _cfg.enableThreeFingerHoriz; }
- (BOOL)fourFingerToggle          { return _cfg.enableFourFingerToggle; }
- (BOOL)edgeFilter                { return _cfg.enableEdgeFilter; }
- (BOOL)threeFingerDrag           { return _cfg.enableThreeFingerDrag; }
- (BOOL)threeFingerLookup         { return _cfg.enableThreeFingerLookup; }
- (BOOL)twoFingerPinch            { return _cfg.enableTwoFingerPinch; }
- (BOOL)dragLock                  { return _cfg.enableDragLock; }
- (uint8_t)cornerSecondaryClick   { return _cfg.cornerSecondaryClick; }
- (BOOL)swipeNav                  { return _cfg.enableSwipeNav; }
- (BOOL)fourFingerVert            { return _cfg.enableFourFingerVert; }
- (BOOL)fourFingerHoriz           { return _cfg.enableFourFingerHoriz; }
- (BOOL)rightEdgeNotif            { return _cfg.enableRightEdgeNotif; }
- (BOOL)showDesktopPinch          { return _cfg.enableShowDesktopPinch; }
- (BOOL)smartZoom                 { return _cfg.enableSmartZoom; }
- (BOOL)fourFingerSingleTapToggle { return _cfg.fourFingerSingleTapToggle; }
- (int32_t)displayRotationDeg     { return _displayRotDeg; }
- (uint32_t)builtinDisplayID      { return static_cast<uint32_t>(resolveBuiltinDisplayID()); }
- (BOOL)hasExternalDisplay        { return _hasExternalDisplay; }
- (int32_t)externalDisplayRotationDeg { return _externalDisplayRotDeg; }
- (BOOL)autoRotateEnable          { return _cfg.autoRotateEnable; }
- (BOOL)rotationLocked            { return _cfg.rotationLocked; }
- (BOOL)dynamicVolumeKeys         { return _cfg.dynamicVolumeKeys; }
- (BOOL)rotationAnimation         { return _rotationAnimation; }
- (BOOL)rotationHUD               { return _rotationHUD; }
- (int32_t)imuOrient              { return _imuOrient; }
- (uint32_t)imuOrientSeq          { return _imuOrientSeq; }

- (void)notifyStateChanged {
    if (self.onStateChanged) self.onStateChanged();
}

- (void)notifyModeSwitched:(uint32_t)m {
    opd_reload_control_center();
    if (self.onModeSwitched) self.onModeSwitched(m);
}

// -----------------------------------------------------------------------------
// Mutators (UI -> Kernel HID + macOS Trackpad Settings defaults)
// -----------------------------------------------------------------------------
- (void)setTouchMode:(uint32_t)newMode {
    if (newMode < 1u || newMode > 4u) return;
    [self pushConfigToKernelWithMode:newMode];
}

- (void)toggleTouchTrackpadMode {
    uint32_t nxt = (_mode == opd2515_touch::kModeTrackpad)
                       ? opd2515_touch::kModeTouch
                       : opd2515_touch::kModeTrackpad;
    [self pushConfigToKernelWithMode:nxt];
}

- (void)commitConfigChange {
    _cfg.enableThreeFinger = (_cfg.enableThreeFingerVert || _cfg.enableThreeFingerHoriz);
    [self pushConfigToKernelWithMode:0];
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)setTrackingScaleValue:(double)scaling {
    _cfg.gainNum = opd2515_touch::macosTrackingScaleToGainQ4(scaling);
    _cfg.gainDen = 16;
    [self commitConfigChange];
}

- (void)setScrollScaleValue:(double)scrolling {
    _cfg.scrollStepPx = opd2515_touch::macosScrollScaleToStepPx(scrolling);
    [self commitConfigChange];
}

- (void)setNaturalScrollValue:(BOOL)v        { _cfg.naturalScroll = v; [self commitConfigChange]; }
- (void)setTapToClickValue:(BOOL)v           { (void)v; _cfg.enableTapToClick = true; [self commitConfigChange]; }
- (void)setTwoFingerRightClickValue:(BOOL)v  { _cfg.enableTwoFingerRightClick = v; [self commitConfigChange]; }
- (void)setTapDragValue:(BOOL)v              { _cfg.enableTapDrag = v; [self commitConfigChange]; }
- (void)setInertiaScrollValue:(BOOL)v        { _cfg.enableInertiaScroll = v; [self commitConfigChange]; }
- (void)setThreeFingerVertValue:(BOOL)v      { _cfg.enableThreeFingerVert = v; [self commitConfigChange]; }
- (void)setThreeFingerHorizValue:(BOOL)v     { _cfg.enableThreeFingerHoriz = v; [self commitConfigChange]; }
- (void)setFourFingerToggleValue:(BOOL)v          { _cfg.enableFourFingerToggle = v; [self commitConfigChange]; }
- (void)setEdgeFilterValue:(BOOL)v                { _cfg.enableEdgeFilter = v; [self commitConfigChange]; }
- (void)setThreeFingerDragValue:(BOOL)v           { _cfg.enableThreeFingerDrag = v; [self commitConfigChange]; }
- (void)setThreeFingerLookupValue:(BOOL)v         { _cfg.enableThreeFingerLookup = v; [self commitConfigChange]; }
- (void)setTwoFingerPinchValue:(BOOL)v            { _cfg.enableTwoFingerPinch = v; [self commitConfigChange]; }
- (void)setDragLockValue:(BOOL)v                  { _cfg.enableDragLock = v; [self commitConfigChange]; }
- (void)setCornerSecondaryClickValue:(uint8_t)v   { _cfg.cornerSecondaryClick = (v <= 2u ? v : 0u); [self commitConfigChange]; }
- (void)setSwipeNavValue:(BOOL)v                  { _cfg.enableSwipeNav = v; [self commitConfigChange]; }
- (void)setFourFingerVertValue:(BOOL)v            { _cfg.enableFourFingerVert = v; [self commitConfigChange]; }
- (void)setFourFingerHorizValue:(BOOL)v           { _cfg.enableFourFingerHoriz = v; [self commitConfigChange]; }
- (void)setRightEdgeNotifValue:(BOOL)v            { _cfg.enableRightEdgeNotif = v; [self commitConfigChange]; }
- (void)setShowDesktopPinchValue:(BOOL)v          { _cfg.enableShowDesktopPinch = v; [self commitConfigChange]; }
- (void)setSmartZoomValue:(BOOL)v                 { _cfg.enableSmartZoom = v; [self commitConfigChange]; }
- (void)setFourFingerSingleTapToggleValue:(BOOL)v { _cfg.fourFingerSingleTapToggle = v; [self commitConfigChange]; }

- (void)resetDefaults {
    uint8_t keepRot = _cfg.displayRotation;
    _cfg = opd2515_touch::defaultGestureConfig();
    _cfg.displayRotation = keepRot;
    _rotationAnimation = NO;
    _rotationHUD = NO;
    [self commitConfigChange];
}

static inline uint64_t opdMonotonicMs(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
}

- (BOOL)isUserInputActiveForRotation {
    return (_prevTouchMask != 0u) || ([NSEvent pressedMouseButtons] != 0u);
}

- (void)clearDeferredAutoRotation {
    opd2515_orient::autoRotateDeferralClear(_autoRotateDeferral);
    [_autoRotateTimer invalidate];
    _autoRotateTimer = nil;
}

- (void)scheduleDeferredAutoRotationCheckMs:(uint64_t)delayMs {
    [_autoRotateTimer invalidate];
    _autoRotateTimer = nil;
    if (delayMs == 0ULL) delayMs = 1ULL;
    __weak __typeof__(self) weakSelf = self;
    NSTimer *timer = [NSTimer timerWithTimeInterval:(double)delayMs / 1000.0
                                            repeats:NO
                                              block:^(NSTimer * _Nonnull t) {
        OPDTouchBridge *s = weakSelf;
        if (!s) return;
        if (s->_autoRotateTimer == t) s->_autoRotateTimer = nil;
        [s flushDeferredAutoRotationIfReady];
    }];
    _autoRotateTimer = timer;
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
}

- (void)applyAutoRotateDecision:(opd2515_orient::AutoRotateDecision)dec {
    if (dec.action == opd2515_orient::kAutoRotateCommitNow) {
        [_autoRotateTimer invalidate];
        _autoRotateTimer = nil;
        [self setDisplayRotationDeg:(int32_t)dec.targetDeg fromUser:NO animated:dec.animated deferOnActiveInput:YES];
    } else if (dec.action == opd2515_orient::kAutoRotateScheduleCheck) {
        [self scheduleDeferredAutoRotationCheckMs:dec.delayMs];
    } else {
        [_autoRotateTimer invalidate];
        _autoRotateTimer = nil;
    }
}

- (void)requestAutoRotationDeg:(int32_t)deg animated:(BOOL)animated {
    if (!isSessionOnConsole() || !_cfg.autoRotateEnable || _cfg.rotationLocked) {
        [self clearDeferredAutoRotation];
        return;
    }
    opd2515_orient::AutoRotateDecision dec = opd2515_orient::autoRotateRequest(
        _autoRotateDeferral, deg, _displayRotDeg, animated ? true : false,
        [self isUserInputActiveForRotation] ? true : false,
        _rotationInFlight ? true : false,
        opdMonotonicMs());
    [self applyAutoRotateDecision:dec];
}

- (void)flushDeferredAutoRotationIfReady {
    if (!_autoRotateDeferral.hasPending) {
        [_autoRotateTimer invalidate];
        _autoRotateTimer = nil;
        return;
    }
    if (!isSessionOnConsole() || !_cfg.autoRotateEnable || _cfg.rotationLocked) {
        [self clearDeferredAutoRotation];
        return;
    }
    opd2515_orient::AutoRotateDecision dec = opd2515_orient::autoRotateOnStateUpdate(
        _autoRotateDeferral, _displayRotDeg,
        [self isUserInputActiveForRotation] ? true : false,
        _rotationInFlight ? true : false,
        opdMonotonicMs());
    [self applyAutoRotateDecision:dec];
}

- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser {
    [self setDisplayRotationDeg:deg fromUser:fromUser animated:_rotationAnimation];
}

- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser animated:(BOOL)animated {
    [self setDisplayRotationDeg:deg fromUser:fromUser animated:animated deferOnActiveInput:NO];
}

- (void)setDisplayRotationDeg:(int32_t)deg
                     fromUser:(BOOL)fromUser
                     animated:(BOOL)animated
           deferOnActiveInput:(BOOL)deferOnActiveInput {
    if (!isSessionOnConsole()) {
        [self clearDeferredAutoRotation];
        return;
    }
    int32_t norm = (int32_t)opd2515_kbd::normalizeRotationDeg((int)deg);
    if (fromUser) {
        [self clearDeferredAutoRotation];
    }
    if (_rotationInFlight) return;
    int32_t cur = readCurrentDisplayRotationDeg();
    if (norm == cur && norm == _displayRotDeg) {
        _cfg.displayRotation = (uint8_t)((norm / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        return;
    }

    _rotationInFlight = YES;
    const uint64_t commitGen = ++_rotationGen;
    const auto beforeDisplays = collectOnlineDisplays();
    const CGDirectDisplayID builtinBefore = static_cast<CGDirectDisplayID>(
        opd2515_orient::selectBuiltinDisplayId(beforeDisplays.data(), beforeDisplays.size(),
                                               static_cast<uint32_t>(CGMainDisplayID())));
    double savedScale = 0.0;
    double savedHz = 0.0;
    snapshotDisplayScaleAndHz(builtinBefore, &savedScale, &savedHz);
    if (self.onBeforeDisplayRotation) {
        self.onBeforeDisplayRotation(norm);
    }

    __weak __typeof__(self) weakSelf = self;
    void (^commit)(void) = ^{
        OPDTouchBridge *s = weakSelf;
        if (!s || commitGen != s->_rotationGen) return;
        if (!isSessionOnConsole()) {
            s->_rotationInFlight = NO;
            [s clearDeferredAutoRotation];
            return;
        }
        if (deferOnActiveInput && !fromUser && (!s->_cfg.autoRotateEnable || s->_cfg.rotationLocked)) {
            s->_rotationInFlight = NO;
            [s clearDeferredAutoRotation];
            return;
        }
        if (deferOnActiveInput && !fromUser &&
            opd2515_orient::autoRotateShouldDeferCommit(
                s->_autoRotateDeferral,
                [s isUserInputActiveForRotation] ? true : false,
                opdMonotonicMs())) {
            s->_rotationInFlight = NO;
            if (s->_autoRotateDeferral.hasPending) {
                [s flushDeferredAutoRotationIfReady];
            } else if (s->_imuOrient >= 0 && s->_imuOrient <= 3) {
                [s requestAutoRotationDeg:(s->_imuOrient * 90) animated:animated];
            }
            return;
        }
        CGDirectDisplayID d = resolveBuiltinDisplayID();
        CGError err = callSLSSetDisplayRotation(d, (uint32_t)norm);
        if (err == kCGErrorSuccess) {
            if (savedScale > 0.5 &&
                opd2515_orient::shouldPreserveBuiltinHiDpiScale(static_cast<uint32_t>(d),
                                                                static_cast<uint32_t>(builtinBefore))) {
                preserveHiDPIScale(d, savedScale, savedHz);
            }
            guardExternalDisplaysAfterRotation(static_cast<uint32_t>(norm), beforeDisplays);
            s->_displayRotDeg = readCurrentDisplayRotationDeg();
            s->_displayScaleMilli = readCurrentEffectiveScaleMilli(d);
            s->_cfg.displayRotation = (uint8_t)((s->_displayRotDeg / 90) & 3);
            [s refreshExternalDisplaySummary];
            [s pushConfigToKernelWithMode:0];
            [s writeSharedRotationState];
            [s syncDisplayStateToUnlockDaemon];
            [s postOrientationDidChange];
            [s notifyStateChanged];
            if (s.onOrientationHUD) {
                s.onOrientationHUD(s->_displayRotDeg, s->_cfg.rotationLocked, NO);
            }
        }
        s->_rotationInFlight = NO;
        [s flushDeferredAutoRotationIfReady];
    };

    if (animated && self.onRotationWillChange) {
        self.onRotationWillChange(norm, commit);
    } else {
        commit();
    }
}

- (void)setAutoRotateEnableValue:(BOOL)v {
    _cfg.autoRotateEnable = v;
    if (!v) [self clearDeferredAutoRotation];
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
    if (v && !_cfg.rotationLocked && _imuOrient >= 0 && _imuOrient <= 3) {
        int32_t targetDeg = _imuOrient * 90;
        [self requestAutoRotationDeg:targetDeg animated:_rotationAnimation];
    }
}

- (void)setRotationLockedValue:(BOOL)v {
    if (_cfg.rotationLocked == v) return;
    _cfg.rotationLocked = v;
    if (v) [self clearDeferredAutoRotation];
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
    if (self.onOrientationHUD) {
        self.onOrientationHUD(_displayRotDeg, v, YES);
    }
    if (!v && _cfg.autoRotateEnable && _imuOrient >= 0 && _imuOrient <= 3) {
        int32_t targetDeg = _imuOrient * 90;
        [self requestAutoRotationDeg:targetDeg animated:_rotationAnimation];
    }
}

- (void)toggleRotationLock {
    [self setRotationLockedValue:!_cfg.rotationLocked];
}

- (void)setDynamicVolumeKeysValue:(BOOL)v {
    _cfg.dynamicVolumeKeys = v;
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
}

- (void)setRotationAnimationValue:(BOOL)v {
    _rotationAnimation = v;
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)setRotationHUDValue:(BOOL)v {
    _rotationHUD = v;
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)refreshExternalDisplaySummary {
    const auto list = collectOnlineDisplays();
    const uint32_t builtinId = opd2515_orient::selectBuiltinDisplayId(
        list.data(), list.size(), static_cast<uint32_t>(CGMainDisplayID()));
    BOOL hasExt = NO;
    int32_t extRot = 0;
    for (const auto &d : list) {
        if (opd2515_orient::isExternalOnlineDisplay(d, builtinId)) {
            hasExt = YES;
            extRot = static_cast<int32_t>(d.rotationDeg);
            break;
        }
    }
    _hasExternalDisplay = hasExt;
    _externalDisplayRotDeg = extRot;
}

- (void)resetExternalDisplaysToUpright {
    if (!isSessionOnConsole()) return;
    const auto list = collectOnlineDisplays();
    const uint32_t builtinId = opd2515_orient::selectBuiltinDisplayId(
        list.data(), list.size(), static_cast<uint32_t>(CGMainDisplayID()));
    BOOL changed = NO;
    for (const auto &d : list) {
        if (opd2515_orient::isExternalOnlineDisplay(d, builtinId) && d.rotationDeg != 0u) {
            if (callSLSSetDisplayRotation(static_cast<CGDirectDisplayID>(d.displayId), 0u) == kCGErrorSuccess) {
                changed = YES;
            }
        }
    }
    [self refreshExternalDisplaySummary];
    if (changed) {
        [self notifyStateChanged];
    }
}

- (void)onSessionDidBecomeActive:(NSNotification *)note {
    (void)note;
    _rotationGen++;
    _rotationInFlight = NO;
    _prevTouchMask = 0u;
    [self clearDeferredAutoRotation];
    opd2515_orient::autoRotateClearLiftHistory(_autoRotateDeferral);
    __weak __typeof__(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(160 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        OPDTouchBridge *s = weakSelf;
        if (!s || !isSessionOnConsole()) return;
        int32_t nowDeg = readCurrentDisplayRotationDeg();
        if (nowDeg != s->_displayRotDeg) {
            s->_displayRotDeg = nowDeg;
            s->_cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
            [s pushConfigToKernelWithMode:0];
            [s writeSharedRotationState];
            [s postOrientationDidChange];
            [s notifyStateChanged];
        }
        // Reconcile locked/fixed desktop orientation first, then live IMU without a blur curtain
        [s reconcileDisplayStateFromUnlockDaemon];
        [s checkKernelOrientPropertyAnimated:NO];
        s->_displayScaleMilli = readCurrentEffectiveScaleMilli(resolveBuiltinDisplayID());
        [s refreshExternalDisplaySummary];
        [s syncDisplayStateToUnlockDaemon];
    });
}

- (void)onScreenParametersChanged:(NSNotification *)note {
    (void)note;
    if (!isSessionOnConsole()) return;
    const auto curDisplays = collectOnlineDisplays();
    const CGDirectDisplayID builtinId = static_cast<CGDirectDisplayID>(
        opd2515_orient::selectBuiltinDisplayId(curDisplays.data(), curDisplays.size(),
                                               static_cast<uint32_t>(CGMainDisplayID())));
    int32_t nowDeg = (int32_t)opd2515_kbd::normalizeRotationDeg((int)llround(CGDisplayRotation(builtinId)));
    // Heal mirrored landscape external displays that inherited a non-zero tablet rotation on hot-plug
    if (!_rotationInFlight) {
        guardExternalDisplaysAfterRotation(static_cast<uint32_t>(nowDeg), curDisplays);
    }
    uint32_t nowScale = readCurrentEffectiveScaleMilli(builtinId);
    const BOOL prevHasExt = _hasExternalDisplay;
    const int32_t prevExtRot = _externalDisplayRotDeg;
    [self refreshExternalDisplaySummary];
    BOOL extChanged = (prevHasExt != _hasExternalDisplay) || (prevExtRot != _externalDisplayRotDeg);
    BOOL changed = (nowDeg != _displayRotDeg) || (nowScale != 0u && nowScale != _displayScaleMilli);
    if (nowDeg != _displayRotDeg) {
        _displayRotDeg = nowDeg;
        _cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        [self postOrientationDidChange];
        [self notifyStateChanged];
    } else if (extChanged) {
        [self notifyStateChanged];
    }
    if (nowScale != 0u) _displayScaleMilli = nowScale;
    if (changed) {
        [self syncDisplayStateToUnlockDaemon];
    }
}

- (void)syncDisplayStateToUnlockDaemon {
    if (!isSessionOnConsole() || !_displaySyncQueue) return;
    CGDirectDisplayID builtinId = resolveBuiltinDisplayID();
    int32_t liveDeg = (int32_t)opd2515_kbd::normalizeRotationDeg((int)llround(CGDisplayRotation(builtinId)));
    uint32_t rotDeg = opd_unlock::normalizeDisplayRotationDeg((int)liveDeg);
    uint32_t scaleMilli = readCurrentEffectiveScaleMilli(builtinId);
    if (scaleMilli == 0u) scaleMilli = _displayScaleMilli;
    std::string builtinUuid = copyBuiltinDisplayUuid(builtinId);
    BOOL autoRot = _cfg.autoRotateEnable;
    BOOL locked  = _cfg.rotationLocked;
    BOOL dynVol  = _cfg.dynamicVolumeKeys;

    dispatch_async(_displaySyncQueue, ^{
        std::string req = "{\"cmd\":\"sync_display_state\",\"rotationDeg\":" + std::to_string(rotDeg) +
                          ",\"scaleMilli\":" + std::to_string(scaleMilli) +
                          ",\"autoRotateEnable\":" + (autoRot ? "true" : "false") +
                          ",\"rotationLocked\":" + (locked ? "true" : "false") +
                          ",\"dynamicVolumeKeys\":" + (dynVol ? "true" : "false");
        if (!builtinUuid.empty()) {
            req += ",\"builtinDisplayUuid\":\"" + opd_unlock::json_detail::escape(builtinUuid) + "\"";
        }
        req += "}";
        std::string resp;
        (void)unlockDaemonRpc(req, resp);
    });
}

- (void)reconcileDisplayStateFromUnlockDaemon {
    if (!isSessionOnConsole()) return;
    std::string resp;
    if (!unlockDaemonRpc("{\"cmd\":\"get_display_state\"}", resp)) return;
    bool present = false;
    if (!opd_unlock::json_detail::findJsonBool(resp, "present", present) || !present) return;
    opd_unlock::DisplayAlignState saved;
    if (!opd_unlock::parseDisplayStateJson(resp, saved)) return;

    // Respect desktop's authoritative user defaults for lock/autoRotate while honoring saved rotationDeg
    saved.autoRotateEnable  = _cfg.autoRotateEnable ? true : false;
    saved.rotationLocked    = _cfg.rotationLocked ? true : false;
    saved.dynamicVolumeKeys = _cfg.dynamicVolumeKeys ? true : false;

    CGDirectDisplayID d = resolveBuiltinDisplayID();
    int32_t curDeg = readCurrentDisplayRotationDeg();
    if (opd_unlock::shouldReconcileDesktopOnResume(saved, curDeg)) {
        [self setDisplayRotationDeg:(int32_t)saved.rotationDeg fromUser:NO animated:NO];
    }
    if (saved.scaleMilli >= 1000u) {
        uint32_t curScale = readCurrentEffectiveScaleMilli(d);
        int32_t diff = (int32_t)curScale - (int32_t)saved.scaleMilli;
        if (curScale > 0u && (diff > 25 || diff < -25)) {
            preserveHiDPIScale(d, (double)saved.scaleMilli / 1000.0, 0.0);
        }
    }
}

- (void)postOrientationDidChange {
    NSString *degStr = [NSString stringWithFormat:@"%d", _displayRotDeg];
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kNotifOrientDidChg
                      object:degStr
                    userInfo:@{ @"rotation": @(_displayRotDeg), @"locked": @(_cfg.rotationLocked) }
          deliverImmediately:YES];
}

- (void)writeSharedRotationState {
    NSString *txt = [NSString stringWithFormat:@"%d %d %d %d %d\n",
                     _displayRotDeg,
                     _cfg.autoRotateEnable ? 1 : 0,
                     _cfg.rotationLocked ? 1 : 0,
                     _cfg.dynamicVolumeKeys ? 1 : 0,
                     _imuOrient];
    [txt writeToFile:kRotStateFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

+ (void)postRemoteCommand:(NSString *)notificationName object:(nullable NSString *)obj {
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:notificationName object:obj userInfo:nil deliverImmediately:YES];
}

static void onTouchScreenReport(void *ctx, IOReturn result, void *sender,
                                IOHIDReportType type, uint32_t reportID,
                                uint8_t *report, CFIndex length) {
    (void)result; (void)sender; (void)type;
    if (reportID != 1u || !report || length < (CFIndex)opd2515_touch::kTouchReportLen) return;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    [self handleRawTouchReport:report length:(size_t)length];
}

static void onTouchScreenRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender; (void)dev;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self) return;
    [self handleTouchScreenDeviceRemoved];
}

// -----------------------------------------------------------------------------
// IOKit HID Feature Report (0x27c6:0x9969 Vendor 0xFF00) & Interest Notification
// -----------------------------------------------------------------------------
- (void)handleRawTouchReport:(const uint8_t *)report length:(size_t)length {
    (void)length;
    auto frame = self.onDirectTouchFrame;
    auto curtainFrame = self.onCurtainTouchFrame;
    const BOOL needContacts = (frame != nil || curtainFrame != nil);
    OPDTouchContact contacts[opd2515_touch::kMaxContacts];
    NSUInteger count = 0;
    bool cancelled = false;
    const uint8_t rotation = static_cast<uint8_t>((_displayRotDeg / 90) & 3);
    int32_t maxX = 0, maxY = 0;
    if (needContacts) opd2515_touch::logicalBoundsForRotation(rotation, maxX, maxY);
    uint32_t mask = 0u;
    int32_t firstX = 0, firstY = 0;
    BOOL haveFirst = NO;
    for (uint32_t i = 0u; i < opd2515_touch::kMaxContacts; ++i) {
        const uint8_t *slot = report + 1u + i * opd2515_touch::kTouchSlotBytes;
        const uint8_t flags = slot[0];
        if ((_prevTouchMask & (1u << i)) && !(flags & opd2515_touch::kFlagConfidence)) {
            cancelled = true;
        }
        if ((flags & opd2515_touch::kFlagTip) != 0u) {
            mask |= (1u << i);
            const int32_t x = slot[2] | (slot[3] << 8);
            const int32_t y = slot[4] | (slot[5] << 8);
            if (!haveFirst) {
                firstX = x;
                firstY = y;
                haveFirst = YES;
            }
            if (needContacts) {
                int32_t lx = 0, ly = 0;
                opd2515_touch::physToLogicalPx(x, y, rotation, lx, ly);
                contacts[count++] = {slot[1], double(lx) / maxX, double(ly) / maxY};
            }
        }
    }
    const uint32_t prev = _prevTouchMask;
    _prevTouchMask = mask;
    if (mask != 0u) {
        opd2515_orient::autoRotateClearLiftHistory(_autoRotateDeferral);
    } else if (prev != 0u) {
        opd2515_orient::autoRotateOnTouchLift(_autoRotateDeferral, opdMonotonicMs());
    }
    if (curtainFrame && (mask || prev)) {
        curtainFrame(contacts, count, cancelled);
    }
    if (frame && _mode == opd2515_touch::kModeTouch && (mask || prev)) {
        frame(contacts, count, cancelled);
    }
    if (prev == 0u && mask != 0u && (mask & (mask - 1u)) == 0u && haveFirst) {
        int rotDeg = (int)llround(CGDisplayRotation(resolveBuiltinDisplayID()));
        uint8_t rot = (uint8_t)(((rotDeg / 90) % 4 + 4) % 4);
        int32_t lx = 0, ly = 0, maxX = opd2515_touch::kPanelMaxX, maxY = opd2515_touch::kPanelMaxY;
        opd2515_touch::physToLogicalPx(firstX, firstY, rot, lx, ly);
        opd2515_touch::logicalBoundsForRotation(rot, maxX, maxY);
        _lastTouchNormX = (maxX > 0) ? ((double)lx / (double)maxX) : 0.0;
        _lastTouchNormY = (maxY > 0) ? ((double)ly / (double)maxY) : 0.0;
        void (^cb)(BOOL, double, double) = self.onTouchScreenEdge;
        if (cb) cb(YES, _lastTouchNormX, _lastTouchNormY);
    } else if (prev != 0u && mask == 0u) {
        void (^cb)(BOOL, double, double) = self.onTouchScreenEdge;
        if (cb) cb(NO, _lastTouchNormX, _lastTouchNormY);
    }
    if (_autoRotateDeferral.hasPending && prev != mask) {
        [self flushDeferredAutoRotationIfReady];
    }
}

- (void)handleTouchScreenDeviceRemoved {
    const uint32_t prev = _prevTouchMask;
    _prevTouchMask = 0u;
    if (prev != 0u) {
        opd2515_orient::autoRotateOnTouchLift(_autoRotateDeferral, opdMonotonicMs());
    }
    if (_autoRotateDeferral.hasPending && prev != 0u) {
        [self flushDeferredAutoRotationIfReady];
    }
}

- (void)setupIOKitBridge {
    _touchMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (_touchMgr) {
        NSDictionary *tMatch = @{
            @(kIOHIDVendorIDKey):  @(0x27c6),
            @(kIOHIDProductIDKey): @(0x9966),
        };
        IOHIDManagerSetDeviceMatching(_touchMgr, (__bridge CFDictionaryRef)tMatch);
        IOHIDManagerRegisterInputReportCallback(_touchMgr, onTouchScreenReport, (__bridge void *)self);
        IOHIDManagerRegisterDeviceRemovalCallback(_touchMgr, onTouchScreenRemoved, (__bridge void *)self);
        IOHIDManagerScheduleWithRunLoop(_touchMgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        IOHIDManagerOpen(_touchMgr, kIOHIDOptionsTypeNone);
    }
    _hidMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (_hidMgr) {
        NSDictionary *match = @{
            @(kIOHIDVendorIDKey):  @(0x27c6),
            @(kIOHIDProductIDKey): @(0x9969),
        };
        IOHIDManagerSetDeviceMatching(_hidMgr, (__bridge CFDictionaryRef)match);
        IOHIDManagerRegisterDeviceMatchingCallback(_hidMgr, onHidDeviceMatched, (__bridge void *)self);
        IOHIDManagerRegisterDeviceRemovalCallback(_hidMgr, onHidDeviceRemoved, (__bridge void *)self);
        IOHIDManagerScheduleWithRunLoop(_hidMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
        IOHIDManagerOpen(_hidMgr, kIOHIDOptionsTypeNone);

        CFSetRef devs = IOHIDManagerCopyDevices(_hidMgr);
        if (devs) {
            std::vector<IOHIDDeviceRef> arr((size_t)CFSetGetCount(devs), NULL);
            if (!arr.empty()) {
                CFSetGetValues(devs, (const void **)arr.data());
                [self attachControlDevice:arr[0]];
            }
            CFRelease(devs);
        }
    }
    [self attachIORegistryInterest];
}

- (void)attachControlDevice:(IOHIDDeviceRef)dev {
    if (!dev) return;
    _ctrlDev = dev;
    IOReturn rc = IOHIDDeviceOpen(_ctrlDev, kIOHIDOptionsTypeNone);
    _hidConnected = (rc == kIOReturnSuccess || rc == kIOReturnExclusiveAccess);
    if (_hidConnected) {
        [self pullFromKernelNotify:NO];
        [self pushConfigToKernelWithMode:0];
        if (_hasDirectRectPrimary) [self sendKbdInjectPacket:_directRectPrimary];
        if (_hasDirectRectSecondary) [self sendKbdInjectPacket:_directRectSecondary];
        {
            uint8_t cpkt[opd2515_kbd::kKbdInjectReportLen] = {0};
            opd2515_kbd::encodeKbdSetCurtainLock(_curtainLockActive ? true : false, cpkt);
            [self sendKbdInjectPacket:cpkt];
        }
        [self notifyStateChanged];
    }
}

- (void)attachIORegistryInterest {
    if (_interestNotif) return;
    CFMutableDictionaryRef matching = IOServiceMatching("Opd2515TouchHid");
    if (!matching) return;
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != KERN_SUCCESS) return;

    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFNumberRef pid = (CFNumberRef)IORegistryEntryCreateCFProperty(svc, CFSTR("ProductID"), kCFAllocatorDefault, 0);
        int pidVal = 0;
        if (pid && CFGetTypeID(pid) == CFNumberGetTypeID()) {
            CFNumberGetValue(pid, kCFNumberIntType, &pidVal);
        }
        if (pid) CFRelease(pid);
        if (pidVal == 0x9969) {
            _ctrlService = svc;
            break;
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);

    if (_ctrlService) {
        // Seed gesture-action sequence BEFORE registering interest notifications so a
        // boot-persistent `Opd2515GestureAction` (e.g. an earlier Power-key lock) is
        // never replayed when the first IMU rotation fires kIOMessageServicePropertyChange.
        [self seedKernelGestureActionBaseline];
        _notifyPort = IONotificationPortCreate(kIOMainPortDefault);
        if (_notifyPort) {
            CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(_notifyPort), kCFRunLoopDefaultMode);
            IOServiceAddInterestNotification(_notifyPort, _ctrlService, kIOGeneralInterest,
                                             onServiceInterest, (__bridge void *)self, &_interestNotif);
        }
    }
}

- (void)seedKernelGestureActionBaseline {
    uint32_t curSeq = 0u;
    if (_ctrlService) {
        CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(
            _ctrlService, CFSTR("Opd2515GestureActionSeq"), kCFAllocatorDefault, 0);
        if (sRef && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
            CFNumberGetValue(sRef, kCFNumberSInt32Type, &curSeq);
        }
        if (sRef) CFRelease(sRef);
    }
    opd2515_touch::seedKernelGestureActionSeq(_actionSeqTracker, curSeq);
}

- (void)reconnectIOKitIfNeeded {
    if (!_ctrlService) [self attachIORegistryInterest];
    if (_hidMgr && !_ctrlDev) {
        CFSetRef devs = IOHIDManagerCopyDevices(_hidMgr);
        if (devs) {
            std::vector<IOHIDDeviceRef> arr((size_t)CFSetGetCount(devs), NULL);
            if (!arr.empty()) {
                CFSetGetValues(devs, (const void **)arr.data());
                [self attachControlDevice:arr[0]];
            }
            CFRelease(devs);
        }
    }
}

- (BOOL)readKernelModeFromIORegistry:(uint32_t *)outMode seq:(uint32_t *)outSeq {
    if (!_ctrlService) return NO;
    CFNumberRef mRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515TouchMode"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515TouchModeSeq"), kCFAllocatorDefault, 0);
    BOOL ok = NO;
    if (mRef && CFGetTypeID(mRef) == CFNumberGetTypeID()) {
        uint32_t m = 0, s = 0;
        CFNumberGetValue(mRef, kCFNumberSInt32Type, &m);
        if (sRef && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
            CFNumberGetValue(sRef, kCFNumberSInt32Type, &s);
        }
        if (outMode) *outMode = m;
        if (outSeq)  *outSeq = s;
        ok = (m >= 1 && m <= 4);
    }
    if (mRef) CFRelease(mRef);
    if (sRef) CFRelease(sRef);
    return ok;
}

- (void)checkKernelGestureAction {
    if (!_ctrlService) return;
    CFNumberRef aRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureAction"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureActionSeq"), kCFAllocatorDefault, 0);
    if (aRef && sRef && CFGetTypeID(aRef) == CFNumberGetTypeID() && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
        uint32_t act = 0, seq = 0;
        CFNumberGetValue(aRef, kCFNumberSInt32Type, &act);
        CFNumberGetValue(sRef, kCFNumberSInt32Type, &seq);
        if (opd2515_touch::consumeKernelGestureActionSeq(_actionSeqTracker, seq)) {
            if (act == opd2515_touch::kGestKeyShowDesktop) {
                sendCoreDockNotification(CFSTR("com.apple.showdesktop.awake"));
            } else if (act == opd2515_touch::kGestKeyLaunchpad) {
                sendCoreDockNotification(CFSTR("com.apple.launchpad.toggle"));
            } else if (act == opd2515_touch::kGestKeyToggleKeyboard) {
                if (self.onToggleKeyboardRequested) self.onToggleKeyboardRequested();
            } else if (act == opd2515_touch::kGestKeyControlCenter) {
                if (self.onTogglePanelRequested) self.onTogglePanelRequested();
            } else if (act == opd2515_touch::kGestKeyLockScreen) {
                if (self.onLockScreenRequested) self.onLockScreenRequested();
            }
        }
    }
    if (aRef) CFRelease(aRef);
    if (sRef) CFRelease(sRef);
}

- (void)checkKernelOrientProperty {
    [self checkKernelOrientPropertyAnimated:_rotationAnimation];
}

- (void)checkKernelOrientPropertyAnimated:(BOOL)animated {
    if (!_ctrlService) return;
    // Never trigger SLSSetDisplayRotation / transition windows while off-console (lockscreen/loginwindow)
    if (!isSessionOnConsole()) return;
    CFNumberRef oRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515Orient"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515OrientSeq"), kCFAllocatorDefault, 0);
    if (oRef && sRef && CFGetTypeID(oRef) == CFNumberGetTypeID() && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
        int32_t o = -1;
        uint32_t seq = 0u;
        CFNumberGetValue(oRef, kCFNumberSInt32Type, &o);
        CFNumberGetValue(sRef, kCFNumberSInt32Type, &seq);
        BOOL valid = (o >= 0 && o <= 3);
        BOOL seqChanged = (seq != 0u && seq != _imuOrientSeq);
        BOOL needsReconcile = (valid && _cfg.autoRotateEnable && !_cfg.rotationLocked &&
                               !animated && (o * 90) != _displayRotDeg);
        if (seqChanged || needsReconcile) {
            _imuOrient = o;
            if (seq != 0u) _imuOrientSeq = seq;
            _cfg.imuValid = valid;
            _cfg.imuOrient = valid ? (uint8_t)o : 0u;
            [self writeSharedRotationState];
            [self notifyStateChanged];
            if (_cfg.imuValid && _cfg.autoRotateEnable && !_cfg.rotationLocked) {
                int32_t targetDeg = o * 90;
                [self requestAutoRotationDeg:targetDeg animated:animated];
            }
        }
    }
    if (oRef) CFRelease(oRef);
    if (sRef) CFRelease(sRef);
}

- (void)handleKernelModePropertyChange {
    [self checkKernelGestureAction];
    [self checkKernelOrientProperty];
    uint32_t newMode = _mode, newSeq = _modeSeq;
    if ([self readKernelModeFromIORegistry:&newMode seq:&newSeq]) {
        BOOL changed = (newMode != _mode) || (newSeq != _modeSeq && _modeSeq != 0);
        _mode = newMode;
        _modeSeq = newSeq;
        if (changed) {
            [self writeSharedModeState];
            [self notifyStateChanged];
            [self notifyModeSwitched:_mode];
        }
    }
}

- (BOOL)pullFromKernelNotify:(BOOL)shouldNotify {
    if (_ctrlDev) {
        uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {0};
        CFIndex len = sizeof(buf);
        IOReturn rc = IOHIDDeviceGetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                           opd2515_touch::kTouchCtrlReportId, buf, &len);
        if (rc == kIOReturnSuccess) {
            uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
            if (len >= (CFIndex)sizeof(pkt)) {
                memcpy(pkt, buf, sizeof(pkt));
            } else if (len == (CFIndex)(sizeof(pkt) - 1)) {
                pkt[0] = opd2515_touch::kTouchCtrlReportId;
                memcpy(pkt + 1, buf, sizeof(pkt) - 1);
            }
            opd2515_touch::TouchControlDecoded dec = {};
            if (opd2515_touch::decodeTouchControlReport(pkt, _cfg, dec)) {
                BOOL modeChanged = (dec.mode != _mode) && (_modeSeq != 0);
                _mode = dec.mode;
                _modeSeq = dec.modeSeq;
                [self writeSharedModeState];
                if (modeChanged && shouldNotify) [self notifyModeSwitched:_mode];
                return YES;
            }
        }
    }
    uint32_t m = _mode, s = _modeSeq;
    if ([self readKernelModeFromIORegistry:&m seq:&s]) {
        BOOL modeChanged = (m != _mode) && (_modeSeq != 0);
        _mode = m;
        _modeSeq = s;
        [self writeSharedModeState];
        if (modeChanged && shouldNotify) [self notifyModeSwitched:_mode];
        return YES;
    }
    return NO;
}

- (BOOL)pushConfigToKernelWithMode:(uint32_t)newMode {
    if (!_ctrlDev) return NO;
    uint8_t mask = opd2515_touch::kCtrlApplyConfig | opd2515_touch::kCtrlApplyRotation;
    uint32_t targetMode = _mode;
    if (newMode >= 1u && newMode <= 4u) {
        mask |= opd2515_touch::kCtrlApplyMode;
        targetMode = newMode;
    }
    uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
    opd2515_touch::encodeTouchControlReport(targetMode, _modeSeq, _cfg, mask, pkt);
    IOReturn rc = IOHIDDeviceSetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                       opd2515_touch::kTouchCtrlReportId, pkt, sizeof(pkt));
    if (rc != kIOReturnSuccess) {
        rc = IOHIDDeviceSetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                  opd2515_touch::kTouchCtrlReportId, pkt + 1, sizeof(pkt) - 1);
    }
    if (rc == kIOReturnSuccess && newMode >= 1u && newMode <= 4u) {
        BOOL changed = (newMode != _mode);
        _mode = newMode;
        [self writeSharedModeState];
        [self notifyStateChanged];
        if (changed) [self notifyModeSwitched:_mode];
    }
    return (rc == kIOReturnSuccess);
}

// -----------------------------------------------------------------------------
// Virtual Keyboard Feature Report ID 7 (Zero-TCC 6KRO + Consumer + 2D DirectRect)
// Stage 1 (P0): Offloaded to dedicated QOS_CLASS_USER_INTERACTIVE serial queue so
// IOHIDDeviceSetReport Mach traps NEVER stall @MainActor / 120 Hz UI rendering!
// -----------------------------------------------------------------------------
- (BOOL)sendKbdInjectPacket:(const uint8_t[opd2515_kbd::kKbdInjectReportLen])pkt {
    if (!_ctrlDev) {
        [self reconnectIOKitIfNeeded];
        if (!_ctrlDev) return NO;
    }
    IOHIDDeviceRef dev = _ctrlDev;
    CFRetain(dev);
    NSData *payload = [NSData dataWithBytes:pkt length:opd2515_kbd::kKbdInjectReportLen];
    dispatch_async(_hidIoQueue, ^{
        const uint8_t *bytes = (const uint8_t *)payload.bytes;
        IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                           opd2515_kbd::kKbdInjectReportId,
                                           bytes, opd2515_kbd::kKbdInjectReportLen);
        if (rc != kIOReturnSuccess) {
            (void)IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                       opd2515_kbd::kKbdInjectReportId,
                                       bytes + 1, opd2515_kbd::kKbdInjectReportLen - 1);
        }
        CFRelease(dev);
    });
    return YES;
}

- (BOOL)sendKeyStateMods:(uint8_t)mods keys:(nullable const uint8_t *)keys count:(uint32_t)count {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdSetKeyState(mods, keys, count, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)sendConsumerTap:(uint16_t)usage {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdConsumerTap(usage, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)clearAllKeys {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdClearAll(pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)setDirectTouchRectX0:(uint16_t)x0 y0:(uint16_t)y0 x1:(uint16_t)x1 y1:(uint16_t)y1 flags:(uint8_t)flags {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::KbdDirectRect r = { x0, y0, x1, y1 };
    opd2515_kbd::encodeKbdSetDirectRect(r, flags, pkt);
    if (flags & opd2515_kbd::kKbdRectFlagSecondary) {
        memcpy(_directRectSecondary, pkt, sizeof(pkt));
        _hasDirectRectSecondary = YES;
    } else {
        memcpy(_directRectPrimary, pkt, sizeof(pkt));
        _hasDirectRectPrimary = YES;
    }
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)syncLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    if (NSIsEmptyRect(panelFrame) || screenFrame.size.width <= 1.0 || screenFrame.size.height <= 1.0) {
        return [self clearDirectTouchRect];
    }
    // Convert AppKit bottom-left origin coordinates to Quartz/GT9966 top-down normalized [0..1]
    opd2515_kbd::NormRect nr;
    nr.x0 = (panelFrame.origin.x - screenFrame.origin.x) / screenFrame.size.width;
    nr.x1 = (NSMaxX(panelFrame) - screenFrame.origin.x) / screenFrame.size.width;
    nr.y0 = (NSMaxY(screenFrame) - NSMaxY(panelFrame)) / screenFrame.size.height;
    nr.y1 = (NSMaxY(screenFrame) - panelFrame.origin.y) / screenFrame.size.height;

    opd2515_kbd::KbdDirectRect sr = opd2515_kbd::logicalRectToSensorRect(nr, (int)rotationDeg);
    uint8_t rotCode = (uint8_t)(opd2515_kbd::normalizeRotationDeg((int)rotationDeg) / 90);
    return [self setDirectTouchRectX0:sr.x0 y0:sr.y0 x1:sr.x1 y1:sr.y1 flags:rotCode];
}

- (BOOL)syncSecondaryLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    if (NSIsEmptyRect(panelFrame) || screenFrame.size.width <= 1.0 || screenFrame.size.height <= 1.0) {
        return [self setDirectTouchRectX0:0 y0:0 x1:0 y1:0 flags:opd2515_kbd::kKbdRectFlagSecondary];
    }
    opd2515_kbd::NormRect nr;
    nr.x0 = (panelFrame.origin.x - screenFrame.origin.x) / screenFrame.size.width;
    nr.x1 = (NSMaxX(panelFrame) - screenFrame.origin.x) / screenFrame.size.width;
    nr.y0 = (NSMaxY(screenFrame) - NSMaxY(panelFrame)) / screenFrame.size.height;
    nr.y1 = (NSMaxY(screenFrame) - panelFrame.origin.y) / screenFrame.size.height;
    opd2515_kbd::KbdDirectRect sr = opd2515_kbd::logicalRectToSensorRect(nr, (int)rotationDeg);
    uint8_t rotCode = (uint8_t)(opd2515_kbd::normalizeRotationDeg((int)rotationDeg) / 90) | opd2515_kbd::kKbdRectFlagSecondary;
    return [self setDirectTouchRectX0:sr.x0 y0:sr.y0 x1:sr.x1 y1:sr.y1 flags:rotCode];
}

- (BOOL)clearDirectTouchRect {
    _hasDirectRectPrimary = NO;
    _hasDirectRectSecondary = NO;
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::KbdDirectRect zero = { 0, 0, 0, 0 };
    opd2515_kbd::encodeKbdSetDirectRect(zero, 0, pkt);
    BOOL primaryOk = [self sendKbdInjectPacket:pkt];
    opd2515_kbd::encodeKbdSetDirectRect(zero, opd2515_kbd::kKbdRectFlagSecondary, pkt);
    BOOL secondaryOk = [self sendKbdInjectPacket:pkt];
    return primaryOk && secondaryOk;
}

- (BOOL)setCurtainLockActive:(BOOL)locked {
    _curtainLockActive = locked ? YES : NO;
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdSetCurtainLock(locked ? true : false, pkt);
    return [self sendKbdInjectPacket:pkt];
}

// -----------------------------------------------------------------------------
// External Physical Keyboard Monitor (excludes self 0x0627:0x0001, zero polling)
// -----------------------------------------------------------------------------
- (void)setupExternalKeyboardMonitor {
    _extKbdMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!_extKbdMgr) return;
    NSDictionary *match = @{
        @(kIOHIDDeviceUsagePageKey): @(0x01), // Generic Desktop
        @(kIOHIDDeviceUsageKey):     @(0x06), // Keyboard
    };
    IOHIDManagerSetDeviceMatching(_extKbdMgr, (__bridge CFDictionaryRef)match);
    IOHIDManagerRegisterDeviceMatchingCallback(_extKbdMgr, onExtKbdMatched, (__bridge void *)self);
    IOHIDManagerRegisterDeviceRemovalCallback(_extKbdMgr, onExtKbdRemoved, (__bridge void *)self);
    IOHIDManagerScheduleWithRunLoop(_extKbdMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    IOHIDManagerOpen(_extKbdMgr, kIOHIDOptionsTypeNone);

    CFSetRef devs = IOHIDManagerCopyDevices(_extKbdMgr);
    if (devs) {
        CFIndex cnt = CFSetGetCount(devs);
        if (cnt > 0) {
            std::vector<IOHIDDeviceRef> arr((size_t)cnt, NULL);
            CFSetGetValues(devs, (const void **)arr.data());
            for (IOHIDDeviceRef d : arr) {
                if (d && !isSelfVirtualKeyboard(d)) {
                    [_extKbdSet addObject:[NSValue valueWithPointer:d]];
                }
            }
        }
        CFRelease(devs);
    }
    _hasExternalHardwareKeyboard = (_extKbdSet.count > 0);
}

- (void)handleExternalKeyboardDevice:(IOHIDDeviceRef)dev added:(BOOL)added {
    NSValue *key = [NSValue valueWithPointer:dev];
    if (added) [_extKbdSet addObject:key];
    else       [_extKbdSet removeObject:key];
    BOOL nowHas = (_extKbdSet.count > 0);
    if (nowHas != _hasExternalHardwareKeyboard) {
        _hasExternalHardwareKeyboard = nowHas;
        if (self.onExternalKeyboardChanged) self.onExternalKeyboardChanged(nowHas);
        [self notifyStateChanged];
    }
}

// -----------------------------------------------------------------------------
// Bidirectional Sync with macOS System Settings -> Trackpad Preferences
// -----------------------------------------------------------------------------
static BOOL readOptionalCFBoolPref(CFStringRef key, CFStringRef domain, BOOL *outVal) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return NO;
    BOOL ok = NO;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
        if (outVal) *outVal = CFBooleanGetValue((CFBooleanRef)v) ? YES : NO;
        ok = YES;
    } else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        int iv = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &iv)) {
            if (outVal) *outVal = (iv != 0);
            ok = YES;
        }
    }
    CFRelease(v);
    return ok;
}

static BOOL readCFBoolPref(CFStringRef key, CFStringRef domain, BOOL fallback) {
    BOOL val = fallback;
    return readOptionalCFBoolPref(key, domain, &val) ? val : fallback;
}

static int readCFIntPref(CFStringRef key, CFStringRef domain, int fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return fallback;
    int res = fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &res);
    else if (CFGetTypeID(v) == CFBooleanGetTypeID()) res = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
    CFRelease(v);
    return res;
}

static double readCFDoublePref(CFStringRef key, CFStringRef domain, double fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return fallback;
    double res = fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberDoubleType, &res);
    CFRelease(v);
    return res;
}

- (BOOL)loadMacOSTrackpadPreferencesIntoCfg {
    CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize((__bridge CFStringRef)kDomainMultitouch, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize((__bridge CFStringRef)kDomainApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    opd2515_touch::GestureConfig next = _cfg;
    next.naturalScroll = readCFBoolPref(CFSTR("com.apple.swipescrolldirection"), kCFPreferencesAnyApplication, YES);

    double scaling = readCFDoublePref(CFSTR("com.apple.trackpad.scaling"), kCFPreferencesAnyApplication, 0.875);
    next.gainNum = opd2515_touch::macosTrackingScaleToGainQ4(scaling);
    next.gainDen = 16;

    double scrollSpd = readCFDoublePref(CFSTR("com.apple.trackpad.scrolling"), kCFPreferencesAnyApplication, 0.45);
    next.scrollStepPx = opd2515_touch::macosScrollScaleToStepPx(scrollSpd);

    CFStringRef mt = (__bridge CFStringRef)kDomainMultitouch;
    CFStringRef app = (__bridge CFStringRef)kDomainApp;
    BOOL appTapDragVal = YES;
    BOOL hasAppTapDrag = readOptionalCFBoolPref(CFSTR("VirtualTrackpadTapDrag"), app, &appTapDragVal);
    opd2515_touch::VirtualTrackpadTapPolicyInput tapIn = {};
    tapIn.macosClicking     = readCFBoolPref(CFSTR("Clicking"), mt, YES) ? true : false;
    tapIn.macosDragging     = readCFBoolPref(CFSTR("Dragging"), mt, YES) ? true : false;
    tapIn.hasAppTapDragPref = hasAppTapDrag ? true : false;
    tapIn.appTapDragPref    = appTapDragVal ? true : false;
    opd2515_touch::VirtualTrackpadTapPolicyOutput tapOut = opd2515_touch::resolveVirtualTrackpadTapPolicy(tapIn);

    next.enableTapToClick          = tapOut.enableTapToClick;
    next.enableTwoFingerRightClick = readCFBoolPref(CFSTR("TrackpadRightClick"), mt, YES);
    next.enableTapDrag             = tapOut.enableTapDrag;
    next.enableDragLock            = readCFBoolPref(CFSTR("DragLock"), mt, NO);
    next.enableInertiaScroll       = readCFBoolPref(CFSTR("TrackpadMomentumScroll"), mt, YES);
    next.enableThreeFingerVert     = (readCFIntPref(CFSTR("TrackpadThreeFingerVertSwipeGesture"), mt, 2) != 0);
    next.enableThreeFingerHoriz    = (readCFIntPref(CFSTR("TrackpadThreeFingerHorizSwipeGesture"), mt, 2) != 0);
    next.enableThreeFingerDrag     = readCFBoolPref(CFSTR("TrackpadThreeFingerDrag"), mt, NO);
    next.enableThreeFingerLookup   = (readCFIntPref(CFSTR("TrackpadThreeFingerTapGesture"), mt, 2) != 0);
    next.enableTwoFingerPinch      = readCFBoolPref(CFSTR("TrackpadPinch"), mt, YES);
    int corner                     = readCFIntPref(CFSTR("TrackpadCornerSecondaryClick"), mt, 0);
    next.cornerSecondaryClick      = (corner >= 0 && corner <= 2) ? (uint8_t)corner : 0u;
    next.enableSwipeNav            = readCFBoolPref(CFSTR("AppleEnableSwipeNavigateWithScrolls"), kCFPreferencesAnyApplication, YES);
    next.enableFourFingerVert      = (readCFIntPref(CFSTR("TrackpadFourFingerVertSwipeGesture"), mt, 2) != 0);
    next.enableFourFingerHoriz     = (readCFIntPref(CFSTR("TrackpadFourFingerHorizSwipeGesture"), mt, 2) != 0);
    next.enableRightEdgeNotif      = (readCFIntPref(CFSTR("TrackpadTwoFingerFromRightEdgeSwipeGesture"), mt, 3) != 0);
    next.enableShowDesktopPinch    = (readCFIntPref(CFSTR("TrackpadFiveFingerPinchGesture"), mt, 2) != 0) ||
                                     (readCFIntPref(CFSTR("TrackpadFourFingerPinchGesture"), mt, 2) != 0);
    next.enableSmartZoom           = (readCFIntPref(CFSTR("TrackpadTwoFingerDoubleTapGesture"), mt, 1) != 0);

    next.enableFourFingerToggle    = readCFBoolPref(CFSTR("FourFingerDoubleTapToggle"), app, YES);
    next.fourFingerSingleTapToggle = readCFBoolPref(CFSTR("FourFingerToggleSingleTap"), app, NO);
    next.enableEdgeFilter          = readCFBoolPref(CFSTR("EdgePalmRejection"), app, YES);
    next.autoRotateEnable          = readCFBoolPref(CFSTR("AutoRotateEnable"), app, YES);
    next.rotationLocked            = readCFBoolPref(CFSTR("RotationLocked"), app, NO);
    next.dynamicVolumeKeys         = readCFBoolPref(CFSTR("DynamicVolumeKeys"), app, YES);
    BOOL prevRotAnim               = _rotationAnimation;
    BOOL prevRotHUD                = _rotationHUD;
    BOOL storedRotAnim             = NO;
    BOOL hasStoredRotAnim          = readOptionalCFBoolPref(CFSTR("RotationAnimation"), app, &storedRotAnim);
    BOOL migratedRotAnim           = readCFBoolPref(CFSTR("RotationAnimationDefaultOffV1"), app, NO);
    opd2515_touch::RotationAnimationPrefInput rotAnimIn = {};
    rotAnimIn.hasMigratedDefaultOff = migratedRotAnim ? true : false;
    rotAnimIn.hasStoredPref         = hasStoredRotAnim ? true : false;
    rotAnimIn.storedPref            = storedRotAnim ? true : false;
    opd2515_touch::RotationAnimationPrefOutput rotAnimOut =
        opd2515_touch::resolveRotationAnimationPref(rotAnimIn);
    _rotationAnimation             = rotAnimOut.enabled ? YES : NO;
    if (rotAnimOut.persistMigration) {
        CFPreferencesSetValue(CFSTR("RotationAnimation"), kCFBooleanFalse,
                              app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFPreferencesSetValue(CFSTR("RotationAnimationDefaultOffV1"), kCFBooleanTrue,
                              app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    }
    _rotationHUD                   = readCFBoolPref(CFSTR("RotationHUD"), app, NO);
    next.enableThreeFinger         = (next.enableThreeFingerVert || next.enableThreeFingerHoriz);

    BOOL changed = (memcmp(&next, &_cfg, sizeof(next)) != 0) ||
                   (_rotationAnimation != prevRotAnim) ||
                   (_rotationHUD != prevRotHUD);
    _cfg = next;
    return changed;
}

- (void)saveCfgToMacOSTrackpadPreferences {
    _suppressPrefLoop = YES;
    CFStringRef mt  = (__bridge CFStringRef)kDomainMultitouch;
    CFStringRef app = (__bridge CFStringRef)kDomainApp;

    double scaling   = opd2515_touch::gainQ4ToMacosTrackingScale(opd2515_touch::encodeGainQ4(_cfg));
    double scrollSpd = opd2515_touch::scrollStepPxToMacosScrollScale((uint8_t)_cfg.scrollStepPx);

    CFPreferencesSetValue(CFSTR("com.apple.swipescrolldirection"),
                          _cfg.naturalScroll ? kCFBooleanTrue : kCFBooleanFalse,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFNumberRef scNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &scaling);
    CFPreferencesSetValue(CFSTR("com.apple.trackpad.scaling"), scNum,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(scNum);
    CFNumberRef scrNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &scrollSpd);
    CFPreferencesSetValue(CFSTR("com.apple.trackpad.scrolling"), scrNum,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(scrNum);
    CFPreferencesSetValue(CFSTR("AppleEnableSwipeNavigateWithScrolls"),
                          _cfg.enableSwipeNav ? kCFBooleanTrue : kCFBooleanFalse,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    auto setMTInt = [&](CFStringRef key, int val) {
        CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &val);
        CFPreferencesSetValue(key, n, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFRelease(n);
    };
    CFPreferencesSetValue(CFSTR("TrackpadRightClick"), _cfg.enableTwoFingerRightClick ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("DragLock"), _cfg.enableDragLock ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadMomentumScroll"), _cfg.enableInertiaScroll ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadThreeFingerDrag"), _cfg.enableThreeFingerDrag ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadPinch"), _cfg.enableTwoFingerPinch ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    setMTInt(CFSTR("TrackpadThreeFingerTapGesture"), _cfg.enableThreeFingerLookup ? 2 : 0);
    setMTInt(CFSTR("TrackpadCornerSecondaryClick"), (int)_cfg.cornerSecondaryClick);
    setMTInt(CFSTR("TrackpadThreeFingerVertSwipeGesture"), _cfg.enableThreeFingerVert ? 2 : 0);
    setMTInt(CFSTR("TrackpadThreeFingerHorizSwipeGesture"), _cfg.enableThreeFingerHoriz ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerVertSwipeGesture"), _cfg.enableFourFingerVert ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerHorizSwipeGesture"), _cfg.enableFourFingerHoriz ? 2 : 0);
    setMTInt(CFSTR("TrackpadTwoFingerFromRightEdgeSwipeGesture"), _cfg.enableRightEdgeNotif ? 3 : 0);
    setMTInt(CFSTR("TrackpadFiveFingerPinchGesture"), _cfg.enableShowDesktopPinch ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerPinchGesture"), _cfg.enableShowDesktopPinch ? 2 : 0);
    setMTInt(CFSTR("TrackpadTwoFingerDoubleTapGesture"), _cfg.enableSmartZoom ? 1 : 0);
    CFPreferencesSynchronize(mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    CFPreferencesSetValue(CFSTR("VirtualTrackpadTapDrag"), _cfg.enableTapDrag ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("FourFingerDoubleTapToggle"), _cfg.enableFourFingerToggle ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("FourFingerToggleSingleTap"), _cfg.fourFingerSingleTapToggle ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("EdgePalmRejection"), _cfg.enableEdgeFilter ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("AutoRotateEnable"), _cfg.autoRotateEnable ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("RotationLocked"), _cfg.rotationLocked ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("DynamicVolumeKeys"), _cfg.dynamicVolumeKeys ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("RotationAnimation"), _rotationAnimation ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("RotationAnimationDefaultOffV1"), kCFBooleanTrue,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("RotationHUD"), _rotationHUD ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    [dnc postNotificationName:@"SwipeScrollDirectionDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"TrackingDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"TapBehaviorDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"com.apple.AppleMultitouchTrackpadDomainDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"3FVertSwipeDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"3FHorizSwipeDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"4FVertSwipeDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"4FHorizSwipeDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"AppleEnableSwipeNavigateWithScrollsDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];

    __weak __typeof__(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(220 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        OPDTouchBridge *s = weakSelf;
        if (s) s->_suppressPrefLoop = NO;
    });
}

- (void)setupDistributedNotifications {
    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    NSArray<NSString *> *sysNotifs = @[
        @"TrackingDidChangeNotification",
        @"SwipeScrollDirectionDidChangeNotification",
        @"TapBehaviorDidChangeNotification",
        @"com.apple.AppleMultitouchTrackpadDomainDidChangeNotification",
        @"3FVertSwipeDidChangeNotification",
        @"3FHorizSwipeDidChangeNotification",
        @"4FVertSwipeDidChangeNotification",
        @"4FHorizSwipeDidChangeNotification",
        @"AppleEnableSwipeNavigateWithScrollsDidChangeNotification",
        @"MomentumScrollAvailabilityDidChangeNotification",
        @"UniversalAccessDomainMouseSettingsDidChangeNotification",
    ];
    for (NSString *name in sysNotifs) {
        [dnc addObserver:self selector:@selector(onMacOSTrackpadPrefChanged:) name:name object:nil];
    }
    [dnc addObserver:self selector:@selector(onExternalSetMode:) name:kNotifSetMode object:nil];
    [dnc addObserver:self selector:@selector(onExternalTogglePanel:) name:kNotifTogglePanel object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotation:) name:kNotifSetRotation object:nil];
    [dnc addObserver:self selector:@selector(onExternalToggleRotLock:) name:kNotifToggleRotLock object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetAutoRotate:) name:kNotifSetAutoRotate object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetDynVol:) name:kNotifSetDynVol object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotAnim:) name:kNotifSetRotAnim object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotHUD:) name:kNotifSetRotHUD object:nil];
    [dnc addObserver:self selector:@selector(onExternalControlAction:) name:kNotifControlAction object:nil];
}

- (void)onMacOSTrackpadPrefChanged:(NSNotification *)note {
    (void)note;
    if (_suppressPrefLoop) return;
    if ([self loadMacOSTrackpadPreferencesIntoCfg]) {
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)onExternalSetMode:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    uint32_t target = 0;
    if ([obj isEqualToString:@"trackpad"] || [obj isEqualToString:@"4"]) target = opd2515_touch::kModeTrackpad;
    else if ([obj isEqualToString:@"touch"] || [obj isEqualToString:@"1"]) target = opd2515_touch::kModeTouch;
    else if ([obj isEqualToString:@"mouse"] || [obj isEqualToString:@"2"]) target = opd2515_touch::kModeMouse;
    else if ([obj isEqualToString:@"toggle"]) {
        target = (_mode == opd2515_touch::kModeTrackpad)
                     ? opd2515_touch::kModeTouch
                     : opd2515_touch::kModeTrackpad;
    }
    if (target >= 1u && target <= 4u) [self pushConfigToKernelWithMode:target];
}

- (void)onExternalTogglePanel:(NSNotification *)note {
    (void)note;
    if (self.onTogglePanelRequested) self.onTogglePanelRequested();
}

- (void)onExternalSetRotation:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    int32_t deg = (int32_t)[obj intValue];
    [self setDisplayRotationDeg:deg fromUser:YES];
}

- (void)onExternalToggleRotLock:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if ([obj isEqualToString:@"1"]) [self setRotationLockedValue:YES];
    else if ([obj isEqualToString:@"0"]) [self setRotationLockedValue:NO];
    else [self toggleRotationLock];
}

- (void)onExternalSetAutoRotate:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setAutoRotateEnableValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetDynVol:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setDynamicVolumeKeysValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetRotAnim:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setRotationAnimationValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetRotHUD:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setRotationHUDValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalControlAction:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    NSRange eq = [obj rangeOfString:@"="];
    if (eq.location == NSNotFound) return;
    NSString *action = [obj substringToIndex:eq.location];
    NSString *val = [obj substringFromIndex:eq.location + 1];
    if ([action isEqualToString:@"touch_mode"]) {
        if ([val isEqualToString:@"trackpad"]) [self setTouchMode:opd2515_touch::kModeTrackpad];
        else if ([val isEqualToString:@"mouse"]) [self setTouchMode:opd2515_touch::kModeMouse];
        else [self setTouchMode:opd2515_touch::kModeTouch];
    } else if ([action isEqualToString:@"rotation_lock"]) {
        [self setRotationLockedValue:[val isEqualToString:@"1"]];
    } else if ([action isEqualToString:@"auto_rotate"]) {
        [self setAutoRotateEnableValue:[val isEqualToString:@"1"]];
    }
    if (self.onControlAction) {
        self.onControlAction(action, val);
    }
}

- (void)syncControlWidgetStateWithKeyboardVisible:(BOOL)kbdVis
                                        alsEnable:(BOOL)als
                                    chargeLimitOn:(BOOL)chgOn
                                   chargeLimitPct:(int32_t)chgPct {
    static NSString *sLastJson = nil;
    NSString *modeName = (_mode == opd2515_touch::kModeTrackpad) ? @"trackpad"
                       : (_mode == opd2515_touch::kModeMouse ? @"mouse" : @"touch");
    NSDictionary *dict = @{
        @"touchMode": modeName,
        @"keyboardVisible": @(kbdVis),
        @"rotationLocked": @(_cfg.rotationLocked),
        @"rotationDeg": @(_displayRotDeg),
        @"autoRotate": @(_cfg.autoRotateEnable),
        @"alsEnable": @(als),
        @"chargeLimitOn": @(chgOn),
        @"chargeLimitPct": @(chgPct > 0 ? chgPct : 80),
    };
    NSData *data = [NSJSONSerialization dataWithJSONObject:dict options:NSJSONWritingSortedKeys error:nil];
    if (!data) return;
    NSString *json = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    if (sLastJson && [sLastJson isEqualToString:json]) return;
    sLastJson = json;
    [data writeToFile:kControlStatePath options:NSDataWritingAtomic error:nil];
    opd_reload_control_center();
}

- (void)pollKernelModeAndPrefsLight {
    if (!isSessionOnConsole()) {
        [self clearDeferredAutoRotation];
        return;
    }
    int32_t nowDeg = readCurrentDisplayRotationDeg();
    uint32_t nowScale = readCurrentEffectiveScaleMilli(resolveBuiltinDisplayID());
    const BOOL prevHasExt = _hasExternalDisplay;
    const int32_t prevExtRot = _externalDisplayRotDeg;
    [self refreshExternalDisplaySummary];
    BOOL extChanged = (prevHasExt != _hasExternalDisplay) || (prevExtRot != _externalDisplayRotDeg);
    BOOL dispChanged = (nowDeg != _displayRotDeg) || (nowScale != 0u && nowScale != _displayScaleMilli);
    if (nowDeg != _displayRotDeg) {
        _displayRotDeg = nowDeg;
        _cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        [self postOrientationDidChange];
        [self notifyStateChanged];
    } else if (extChanged) {
        [self notifyStateChanged];
    }
    if (nowScale != 0u) _displayScaleMilli = nowScale;
    if (dispChanged) {
        [self syncDisplayStateToUnlockDaemon];
    }
    [self checkKernelOrientProperty];
    [self flushDeferredAutoRotationIfReady];
    uint32_t m = _mode, s = _modeSeq;
    if ([self readKernelModeFromIORegistry:&m seq:&s]) {
        if (m != _mode || (s != _modeSeq && _modeSeq != 0)) {
            _mode = m;
            _modeSeq = s;
            [self writeSharedModeState];
            [self notifyStateChanged];
            [self notifyModeSwitched:_mode];
        }
    }
    if (!_suppressPrefLoop && [self loadMacOSTrackpadPreferencesIntoCfg]) {
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)writeSharedModeState {
    NSString *name = (_mode == opd2515_touch::kModeTrackpad) ? @"trackpad"
                   : (_mode == opd2515_touch::kModeMouse ? @"mouse" : @"touch");
    [name writeToFile:kStateFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];

    CFStringRef app = (__bridge CFStringRef)kDomainApp;
    CFPreferencesSetValue(CFSTR("CurrentMode"), (__bridge CFStringRef)name,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    int isTp = (_mode == opd2515_touch::kModeTrackpad) ? 1 : 0;
    CFNumberRef isTpNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &isTp);
    CFPreferencesSetValue(CFSTR("IsTrackpadMode"), isTpNum,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(isTpNum);
    CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

@end
