// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDCurtainLockController.swift — Plan B Hybrid Dual-Track 120Hz iPadOS GPU Curtain Lock
// + 6 Mobile Sleep/Battery Iron Rules inside OPDTouchControl.app.
//
// Architecture:
//   - Keeps the Aqua desktop session alive across daily short-press power/cover locks (0ms session switch,
//     eliminating Path 2B SecurityAgentHelper cold-start pulse & audiomxd spin).
//   - CoreAnimation / GPU direct-drive at 120Hz (on-demand NSWindow.displayLink): mutates ONLY
//     CALayer.transform & opacity during drag/spring (ZERO SwiftUI @State re-renders per frame!).
//   - Iron Rule #1: Event-driven Darwin notify from opd-unlockd's kernel-blocking kern.opd2515.screen_wait
//     (0 polling, immune to DarkWake; <= 1 face scan per hardware epoch).
//   - Iron Rule #2: Immediate "Three Zeros" on screenOff==1 (clock timer off, static black 0-fps layer,
//     cancel opd-face-worker & wipe faceToken).
//   - Iron Rule #3: window.isOpaque = true at rest (WindowServer occludes all desktop apps); flips to
//     isOpaque = false on swipe drag frame #1 to reveal live desktop underneath; restores on bounce-back.
//   - Iron Rule #4: Zero IOPMAssertion (never blocks Stage 7 deep sleep) + integrated with opd-unlockd
//     OPDIdleDisplayMonitor 12s lockscreen auto-screen-off.
//   - Iron Rule #5: CADisplayLink attached ONLY during ~300ms drag/spring window; 0 fps at rest (GPU IFPC)
//     and 0% CPU/GPU on desktop.
//   - Iron Rule #6: Passive sleep-duration escalation checked in root opd-unlockd (0 timer wakeups),
//     NSApp.presentationOptions + CGEventTap shortcut containment, root PROC_EXIT crash watchdog ->
//     SACSwitchToLoginWindow() fallback if OPDTouchControl ever exits while locked.

import AppKit
import CoreGraphics
import QuartzCore
import SwiftUI
import notify

// MARK: - Curtain Observable UI Model (ONLY updated on discrete state changes, NEVER per-frame during drag!)

@MainActor
final class OPDCurtainUIState: ObservableObject {
    @Published var username: String = NSUserName()
    @Published var now: Date = Date()
    @Published var phase: OPDCurtainPhase = .hidden
    @Published var faceStatus: String = "idle" // idle | scanning | verified | failed | spoof | need_pin | unavailable
    @Published var faceMessage: String = "轻点刷脸"
    @Published var showPinDrawer: Bool = false
    @Published var inputMode: String = "pin"   // pin | pattern | native
    @Published var pinEnabled: Bool = true
    @Published var pinLength: Int = 4
    @Published var patternEnabled: Bool = false
    @Published var hidePattern: Bool = false
    @Published var enteredPin: String = ""
    @Published var nativePassword: String = ""
    @Published var bannerMessage: String = ""
    @Published var cooldownSec: Int = 0
    @Published var forceNative: Bool = false
    @Published var isVerifyingSecret: Bool = false
    @Published var shakeTrigger: CGFloat = 0
    @Published var swipeHintBounce: Bool = false
}

// MARK: - Curtain Borderless Fullscreen Window (Shortcut Shield + Key Routing)

final class OPDCurtainWindow: NSWindow {
    var onKeyEvent: ((NSEvent) -> Bool)?
    var shouldSwallowPointerEvent: ((NSEvent) -> Bool)?

    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }

    override func sendEvent(_ event: NSEvent) {
        switch event.type {
        case .directTouch, .leftMouseDown, .leftMouseDragged, .leftMouseUp:
            if let swallow = shouldSwallowPointerEvent, swallow(event) {
                return
            }
        default:
            break
        }
        super.sendEvent(event)
    }

    override func keyDown(with event: NSEvent) {
        if let handler = onKeyEvent, handler(event) {
            return
        }
        // Pass non-swallowed keys (e.g. SecureField input in native password mode) to responder chain.
        super.keyDown(with: event)
    }

    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        if let handler = onKeyEvent, handler(event) {
            return true
        }
        return super.performKeyEquivalent(with: event)
    }
}

/// Unconstrained borderless window for the oversized 2M x 2M seamless wallpaper rotation backdrop
/// so AppKit never shifts or clips negative origins during 90/180/270-degree display rotation.
final class OPDUncroppedBackdropWindow: NSWindow {
    override func constrainFrameRect(_ frameRect: NSRect, to screen: NSScreen?) -> NSRect {
        frameRect
    }
}

/// Full-bleed aspect-fill wallpaper + scrim view hosted inside OPDUncroppedBackdropWindow.
/// Eliminates BOTH desktop flash AND uncovered black strips during 90/180/270-degree rotations.
final class OPDCurtainBackdropView: NSView {
    private let wallpaperLayer = CALayer()
    private let scrimLayer = CALayer()
    private let blackLayer = CALayer()

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = true
        layer?.backgroundColor = NSColor(calibratedRed: 0.05, green: 0.08, blue: 0.15, alpha: 1.0).cgColor

        wallpaperLayer.contentsGravity = .resizeAspectFill
        wallpaperLayer.masksToBounds = true
        wallpaperLayer.frame = bounds
        layer?.addSublayer(wallpaperLayer)

        scrimLayer.backgroundColor = NSColor(calibratedRed: 0.03, green: 0.05, blue: 0.10, alpha: 0.36).cgColor
        scrimLayer.frame = bounds
        layer?.addSublayer(scrimLayer)

        blackLayer.backgroundColor = NSColor.black.cgColor
        blackLayer.isHidden = true
        blackLayer.frame = bounds
        layer?.addSublayer(blackLayer)
    }

    required init?(coder: NSCoder) { fatalError() }

    func setWallpaperCG(_ cg: CGImage?) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        wallpaperLayer.contents = cg
        wallpaperLayer.frame = bounds
        scrimLayer.frame = bounds
        CATransaction.commit()
    }

    func setStaticBlack(_ enabled: Bool) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        blackLayer.isHidden = !enabled
        blackLayer.frame = bounds
        CATransaction.commit()
    }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        wallpaperLayer.frame = bounds
        scrimLayer.frame = bounds
        blackLayer.frame = bounds
        CATransaction.commit()
    }
}

// MARK: - CoreAnimation 120Hz Direct-Drive Interactive Canvas

@available(macOS 26.0, *)
final class OPDCurtainInteractiveCanvas: NSView {
    override var isFlipped: Bool { true }

    let desktopRevealDimLayer = CALayer()
    let curtainSlideContainer = NSView()
    let wallpaperHostView = NSView()
    let wallpaperLayer = CALayer()
    let wallpaperScrimLayer = CALayer()
    let blackCoverLayer = CALayer()

    private var hostingView: NSHostingView<OPDCurtainCoverSheetView>?

    // Direct-drive gesture callbacks (zero SwiftUI overhead)
    var canStartSwipeDrag: (() -> Bool)?
    var canSwipeUpToPin: (() -> Bool)?
    var onTouchPing: (() -> Void)?
    var onSwipeDragBegan: ((Double, String) -> Void)?
    var onSwipeDragMoved: ((Double, Double) -> Void)?
    var onSwipeDragEnded: ((Double, Double, String, Bool) -> Void)?
    var onBottomBezelSwipeCommit: ((Double, Double) -> Void)?
    var onSwipeUpToPin: (() -> Void)?

    private var localMouseMonitor: Any?
    private var mouseTrackingSwipe = false
    private var mouseTrackingPinReveal = false
    private var mouseSwipeEngaged = false
    private var mouseDragStartY: Double = 0
    private var mouseLastRawDy: Double = 0
    var touchTracker = OPDCurtainTouchTracker()

    /// 120Hz hardware touch entry fed directly from OPDTouchBridge.onCurtainTouchFrame
    /// (IOKit HID 0x27c6:0x9966, rotation-corrected upright [0,1] coords). Bypasses AppKit
    /// NSHostingView direct-touch routing so 1-finger upward swipe works across 100% of the screen.
    func handleHardwareTouchFrame(contacts: [OPDCurtainTouchSample], cancelled: Bool) {
        let now = CACurrentMediaTime()
        let action = touchTracker.processFrame(
            contacts: contacts,
            cancelled: cancelled,
            screenWidth: Double(bounds.width),
            screenHeight: Double(bounds.height),
            timeSec: now,
            canSwipeUnlock: canStartSwipeDrag?() == true,
            canSwipeUpToPin: canSwipeUpToPin?() == true
        )
        switch action {
        case .none:
            break
        case .ping:
            onTouchPing?()
        case .dragBegan(let dy, let t):
            onSwipeDragBegan?(t, "hid")
            onSwipeDragMoved?(dy, t)
        case .dragMoved(let dy, let t):
            onSwipeDragMoved?(dy, t)
        case .dragEnded(let dy, let t, let cancelled):
            onSwipeDragEnded?(dy, t, "hid", cancelled)
        case .bottomBezelSwipeUpCommit(let dy, let t):
            onBottomBezelSwipeCommit?(dy, t)
        case .revealPinDrawer:
            onSwipeUpToPin?()
        }
    }

    func shouldSwallowAppKitPointerEvent(_ event: NSEvent) -> Bool {
        let now = CACurrentMediaTime()
        if touchTracker.shouldSuppressAppKitClick(at: now) {
            return true
        }
        return false
    }

    func installWindowDragMonitor(for win: NSWindow) {
        removeWindowDragMonitor()
        // Mouse / trackpad / USB-HID cursor drag path (ignored ONLY while hardware touch is active/engaged)
        localMouseMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown, .leftMouseDragged, .leftMouseUp]) { [weak self, weak win] event in
            guard let self, let win, event.window === win else { return event }
            let now = CACurrentMediaTime()
            if self.touchTracker.isFingerDown || self.touchTracker.shouldSuppressAppKitClick(at: now) {
                return self.touchTracker.shouldSuppressAppKitClick(at: now) ? nil : event
            }
            // Convert AppKit bottom-left window Y to flipped top-down Y (upward motion -> negative dy)
            let winH = Double(win.frame.height)
            let flippedY = winH - Double(event.locationInWindow.y)
            switch event.type {
            case .leftMouseDown:
                self.onTouchPing?()
                self.mouseDragStartY = flippedY
                self.mouseLastRawDy = 0
                self.mouseSwipeEngaged = false
                if self.canStartSwipeDrag?() == true {
                    self.mouseTrackingSwipe = true
                    self.mouseTrackingPinReveal = false
                } else if self.canSwipeUpToPin?() == true {
                    self.mouseTrackingSwipe = false
                    self.mouseTrackingPinReveal = true
                } else {
                    self.mouseTrackingSwipe = false
                    self.mouseTrackingPinReveal = false
                }
                return event

            case .leftMouseDragged:
                let dy = flippedY - self.mouseDragStartY
                self.mouseLastRawDy = dy
                if self.mouseTrackingSwipe {
                    if !self.mouseSwipeEngaged && dy < -8.0 {
                        self.mouseSwipeEngaged = true
                        self.onSwipeDragBegan?(now, "mouse")
                    }
                    if self.mouseSwipeEngaged {
                        self.onSwipeDragMoved?(dy, now)
                        return nil
                    }
                } else if self.mouseTrackingPinReveal && !self.mouseSwipeEngaged && dy < -48.0 {
                    self.mouseSwipeEngaged = true
                    self.mouseTrackingPinReveal = false
                    self.onSwipeUpToPin?()
                    return nil
                }
                return event

            case .leftMouseUp:
                let wasSwipe = self.mouseTrackingSwipe && self.mouseSwipeEngaged
                self.mouseTrackingSwipe = false
                self.mouseTrackingPinReveal = false
                self.mouseSwipeEngaged = false
                if wasSwipe {
                    self.onSwipeDragEnded?(self.mouseLastRawDy, now, "mouse", false)
                    return nil
                }
                return event

            default:
                return event
            }
        }
    }

    func cancelActiveTracking() {
        touchTracker.reset()
        mouseTrackingSwipe = false
        mouseTrackingPinReveal = false
        mouseSwipeEngaged = false
    }

    func removeWindowDragMonitor() {
        if let m = localMouseMonitor {
            NSEvent.removeMonitor(m)
            localMouseMonitor = nil
        }
        cancelActiveTracking()
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        allowedTouchTypes = [.direct]
        layer?.backgroundColor = NSColor.clear.cgColor

        // 1. Pure GPU hardware-composited desktop reveal dim scrim (replaces expensive behind-window
        //    NSVisualEffectView cold-allocation that caused a 72ms frame-#1 hitch on 2520x1680).
        desktopRevealDimLayer.backgroundColor = NSColor.black.cgColor
        desktopRevealDimLayer.opacity = 0.0
        desktopRevealDimLayer.isHidden = true
        desktopRevealDimLayer.frame = bounds
        layer?.addSublayer(desktopRevealDimLayer)

        // 2. Slide container: entire Cover Sheet translates on GPU layer via CATransform3DMakeTranslation
        curtainSlideContainer.wantsLayer = true
        curtainSlideContainer.allowedTouchTypes = [.direct]
        curtainSlideContainer.layer?.backgroundColor = NSColor.clear.cgColor
        curtainSlideContainer.frame = bounds
        curtainSlideContainer.autoresizingMask = [.width, .height]
        addSubview(curtainSlideContainer)

        // 2a. Full-bleed aspect-fill wallpaper layer (0 black letterbox bars in portrait & landscape!)
        //     Gives 100% WindowServer desktop occlusion at rest (window.isOpaque == true).
        wallpaperHostView.wantsLayer = true
        wallpaperHostView.allowedTouchTypes = [.direct]
        wallpaperHostView.layer?.masksToBounds = true
        wallpaperHostView.layer?.backgroundColor = NSColor(calibratedRed: 0.05, green: 0.08, blue: 0.15, alpha: 1.0).cgColor
        wallpaperHostView.frame = bounds
        wallpaperHostView.autoresizingMask = [.width, .height]
        curtainSlideContainer.addSubview(wallpaperHostView)

        wallpaperLayer.contentsGravity = .resizeAspectFill
        wallpaperLayer.masksToBounds = true
        wallpaperHostView.layer?.addSublayer(wallpaperLayer)

        wallpaperScrimLayer.backgroundColor = NSColor(calibratedRed: 0.03, green: 0.05, blue: 0.10, alpha: 0.36).cgColor
        wallpaperHostView.layer?.addSublayer(wallpaperScrimLayer)

        // 3. Static solid black cover (Iron Rule #2: active when screenOff==1, 0 GPU blur, 0 fps)
        blackCoverLayer.backgroundColor = NSColor.black.cgColor
        blackCoverLayer.isHidden = true
        layer?.addSublayer(blackCoverLayer)
    }

    required init?(coder: NSCoder) { fatalError() }

    func mountCoverSheet(_ rootView: OPDCurtainCoverSheetView) {
        hostingView?.removeFromSuperview()
        let hv = NSHostingView(rootView: rootView)
        hv.wantsLayer = true
        hv.allowedTouchTypes = [.direct]
        hv.layer?.backgroundColor = NSColor.clear.cgColor
        hv.frame = curtainSlideContainer.bounds
        hv.autoresizingMask = [.width, .height]
        curtainSlideContainer.addSubview(hv)
        hostingView = hv
    }

    private(set) var sourceWallpaperCG: CGImage?

    func setWallpaperImage(_ img: NSImage?) {
        if let img {
            var rect = NSRect(origin: .zero, size: img.size)
            sourceWallpaperCG = img.cgImage(forProposedRect: &rect, context: nil, hints: nil)
        } else {
            sourceWallpaperCG = nil
        }
        applyCroppedWallpaper()
    }

    /// Explicitly synchronize every subview and sublayer to `bounds` so orientation flips
    /// (840x1260 <-> 1260x840) NEVER leave stale un-resized wallpaper or SwiftUI frames.
    func syncSubtreeFrames() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let b = bounds
        desktopRevealDimLayer.frame = b
        blackCoverLayer.frame = b
        curtainSlideContainer.frame = b
        wallpaperHostView.frame = curtainSlideContainer.bounds
        hostingView?.frame = curtainSlideContainer.bounds
        CATransaction.commit()
        applyCroppedWallpaper()
    }

    /// Mathematically center-crops the wallpaper CGImage to match the exact current screen
    /// aspect ratio (3:2 landscape or 2:3 portrait) so there are NEVER black letterbox bars.
    func applyCroppedWallpaper() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let targetBounds = wallpaperHostView.bounds
        wallpaperLayer.frame = targetBounds
        wallpaperScrimLayer.frame = targetBounds
        if let cg = sourceWallpaperCG, targetBounds.width >= 16, targetBounds.height >= 16 {
            let srcW = CGFloat(cg.width)
            let srcH = CGFloat(cg.height)
            let targetAspect = targetBounds.width / targetBounds.height
            let srcAspect = srcW / max(1.0, srcH)
            var cropRect = CGRect(x: 0, y: 0, width: srcW, height: srcH)
            if srcAspect > targetAspect + 0.005 {
                let cw = srcH * targetAspect
                cropRect = CGRect(x: (srcW - cw) * 0.5, y: 0, width: cw, height: srcH)
            } else if srcAspect < targetAspect - 0.005 {
                let ch = srcW / targetAspect
                cropRect = CGRect(x: 0, y: (srcH - ch) * 0.5, width: srcW, height: ch)
            }
            wallpaperLayer.contentsGravity = .resizeAspectFill
            wallpaperLayer.contents = cg.cropping(to: cropRect.integral) ?? cg
            wallpaperHostView.layer?.backgroundColor = NSColor(calibratedRed: 0.05, green: 0.08, blue: 0.15, alpha: 1.0).cgColor
        } else {
            wallpaperLayer.contents = nil
            wallpaperHostView.layer?.backgroundColor = NSColor(calibratedRed: 0.05, green: 0.08, blue: 0.15, alpha: 1.0).cgColor
        }
        CATransaction.commit()
    }

    override func layout() {
        super.layout()
        syncSubtreeFrames()
    }

    /// CoreAnimation direct-drive update (called ONLY from 120Hz CADisplayLink or discrete state transitions).
    /// Mutates ONLY pure GPU CALayer transform & opacity (0 SwiftUI re-renders, 0 backdrop blur allocation).
    func applyGpuTransform(translationY: Double, revealDesktop: Bool) {
        let h = Double(max(bounds.height, 320.0))
        let progress = OPDCurtainPhysics.dismissProgress(translationY: translationY, screenHeight: h)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        curtainSlideContainer.layer?.transform = CATransform3DMakeTranslation(0, CGFloat(translationY), 0)
        if revealDesktop {
            desktopRevealDimLayer.isHidden = false
            desktopRevealDimLayer.opacity = Float(OPDCurtainPhysics.scrimOpacity(progress: progress))
            // Subtle iPadOS sheet opacity ease near top edge while keeping crisp full-bleed Cover Sheet
            curtainSlideContainer.layer?.opacity = Float(max(0.20, 1.0 - progress * 0.45))
        } else {
            desktopRevealDimLayer.isHidden = true
            desktopRevealDimLayer.opacity = 0.0
            curtainSlideContainer.layer?.opacity = 1.0
        }
        CATransaction.commit()
    }

    func setStaticBlackCover(_ enabled: Bool) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        blackCoverLayer.isHidden = !enabled
        curtainSlideContainer.isHidden = enabled
        if enabled {
            desktopRevealDimLayer.isHidden = true
            desktopRevealDimLayer.opacity = 0.0
        }
        CATransaction.commit()
    }

    deinit {
        removeWindowDragMonitor()
    }
}

// MARK: - Pure iPadOS Cover Sheet + On-Demand PIN / 3x3 Pattern / Native Drawer

@available(macOS 26.0, *)
struct OPDCurtainCoverSheetView: View {
    @ObservedObject var ui: OPDCurtainUIState
    let onTapFaceRetry: () -> Void
    let onTapQuickOpen: () -> Void
    let onTapShowPin: () -> Void
    let onTapBackToCover: () -> Void
    let onDigit: (String) -> Void
    let onDeleteDigit: () -> Void
    let onSubmitPattern: ([Int]) -> Void
    let onSubmitNative: () -> Void
    let onSwitchMode: (String) -> Void

    @FocusState private var nativeFieldFocused: Bool

    private static let dateFormatter: DateFormatter = {
        let f = DateFormatter()
        f.locale = Locale(identifier: "zh_CN")
        f.dateFormat = "M月d日 EEEE"
        return f
    }()

    private static let timeFormatter: DateFormatter = {
        let f = DateFormatter()
        f.dateFormat = "HH:mm"
        return f
    }()

    var body: some View {
        GeometryReader { geo in
            let isLandscape = geo.size.width > geo.size.height
            ZStack {
                if ui.showPinDrawer {
                    pinDrawerLayout(geo: geo, isLandscape: isLandscape)
                        .transition(.opacity.combined(with: .scale(scale: 0.96)))
                } else {
                    pureCoverSheetLayout(geo: geo, isLandscape: isLandscape)
                        .transition(.opacity)
                }
            }
            .frame(width: geo.size.width, height: geo.size.height)
            .animation(.spring(response: 0.30, dampingFraction: 0.84), value: ui.showPinDrawer)
        }
        .ignoresSafeArea()
    }

    @ViewBuilder
    private func pureCoverSheetLayout(geo: GeometryProxy, isLandscape: Bool) -> some View {
        VStack(spacing: 0) {
            // Top Lock Icon (iPadOS padlock with spring unlock animation)
            VStack(spacing: isLandscape ? 8 : 12) {
                Image(systemName: ui.faceStatus == "verified" ? "lock.open.fill" : "lock.fill")
                    .font(.system(size: isLandscape ? 26 : 30, weight: .semibold))
                    .foregroundStyle(ui.faceStatus == "verified" ? Color.green : Color.white.opacity(0.92))
                    .scaleEffect(ui.faceStatus == "verified" ? 1.15 : 1.0)
                    .shadow(color: .black.opacity(0.35), radius: 6, y: 2)
                    .animation(.spring(response: 0.30, dampingFraction: 0.60), value: ui.faceStatus)

                Text(Self.dateFormatter.string(from: ui.now))
                    .font(.system(size: isLandscape ? 20 : 22, weight: .semibold, design: .rounded))
                    .foregroundStyle(.white.opacity(0.92))
                    .shadow(color: .black.opacity(0.38), radius: 5, y: 1)

                Text(Self.timeFormatter.string(from: ui.now))
                    .font(.system(size: isLandscape ? 86 : 104, weight: .bold, design: .rounded))
                    .monospacedDigit()
                    .foregroundStyle(.white)
                    .shadow(color: .black.opacity(0.42), radius: 10, y: 3)

                facePill
                    .padding(.top, 4)
            }
            .padding(.top, isLandscape ? max(42, geo.size.height * 0.11) : max(76, geo.size.height * 0.12))

            Spacer()

            // Bottom Cover Sheet controls: subtle "使用密码" button + iOS Home Indicator
            VStack(spacing: 14) {
                Button(action: onTapShowPin) {
                    HStack(spacing: 6) {
                        Image(systemName: "key.fill")
                            .font(.system(size: 12, weight: .semibold))
                        Text("输入密码")
                            .font(.system(size: 13, weight: .medium, design: .rounded))
                    }
                    .foregroundStyle(.white.opacity(0.86))
                    .padding(.horizontal, 16)
                    .padding(.vertical, 8)
                    .glassEffect(.clear.tint(.black.opacity(0.22)).interactive(), in: Capsule())
                    .overlay(Capsule().strokeBorder(Color.white.opacity(0.20), lineWidth: 0.75))
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()

                // Pure iOS/iPadOS Home Indicator hint (swipe UP anywhere on screen to unlock;
                // tapping gives a subtle bounce hint instead of auto-opening so swipe feels 1:1!)
                VStack(spacing: 7) {
                    HStack(spacing: 5) {
                        if ui.faceStatus == "verified" {
                            Image(systemName: "chevron.compact.up")
                                .font(.system(size: 14, weight: .bold))
                        }
                        Text(ui.faceStatus == "verified" ? "向上轻扫以解锁" : "向上轻扫输入密码")
                            .font(.system(size: 13.5, weight: .semibold, design: .rounded))
                    }
                    .foregroundStyle(.white.opacity(ui.faceStatus == "verified" ? 0.96 : 0.78))
                    .shadow(color: .black.opacity(0.45), radius: 4, y: 1)

                    Capsule()
                        .fill(Color.white.opacity(ui.faceStatus == "verified" ? 0.94 : 0.72))
                        .frame(width: 142, height: 5)
                        .shadow(color: .black.opacity(0.35), radius: 3, y: 1)
                }
                .padding(.horizontal, 30)
                .padding(.vertical, 8)
                .contentShape(Rectangle())
                .onTapGesture {
                    if ui.faceStatus == "verified" {
                        onTapQuickOpen()
                    } else {
                        onTapShowPin()
                    }
                }
            }
            .padding(.bottom, 28)
        }
    }

    @ViewBuilder
    private var facePill: some View {
        let canRetry = (ui.faceStatus == "idle" || ui.faceStatus == "failed" ||
                        ui.faceStatus == "spoof" || ui.faceStatus == "unavailable")
        let iconName: String = {
            switch ui.faceStatus {
            case "verified": return "checkmark.circle.fill"
            case "spoof":    return "exclamationmark.shield.fill"
            default:         return "faceid"
            }
        }()
        let tint: Color = {
            switch ui.faceStatus {
            case "verified": return .green
            case "scanning": return Color(red: 0.25, green: 0.72, blue: 1.0)
            case "spoof":    return .orange
            case "failed":   return Color(red: 1.0, green: 0.45, blue: 0.42)
            default:         return .white.opacity(0.92)
            }
        }()
        Button(action: {
            if ui.faceStatus == "verified" {
                onTapQuickOpen()
            } else if canRetry {
                onTapFaceRetry()
            }
        }) {
            HStack(spacing: 8) {
                Image(systemName: iconName)
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(tint)
                Text(ui.faceMessage.isEmpty ? "面容解锁" : ui.faceMessage)
                    .font(.system(size: 13.5, weight: .medium, design: .rounded))
                    .foregroundStyle(.white.opacity(0.94))
                    .lineLimit(1)
            }
            .padding(.horizontal, 16)
            .padding(.vertical, 8)
            .glassEffect(.clear.tint(ui.faceStatus == "verified" ? Color.green.opacity(0.24) : Color.black.opacity(0.22)).interactive(), in: Capsule())
            .overlay(Capsule().strokeBorder(tint.opacity(ui.faceStatus == "verified" ? 0.60 : 0.24), lineWidth: 0.9))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }

    @ViewBuilder
    private func pinDrawerLayout(geo: GeometryProxy, isLandscape: Bool) -> some View {
        let shortSide = min(geo.size.width, geo.size.height)
        let effScale = max(1.0, min(3.5, 1680.0 / max(1.0, shortSide)))
        let physTarget = max(72.0, min(88.0, 184.0 / effScale))
        let btnDia: CGFloat = isLandscape
            ? min(physTarget, max(62.0, (geo.size.height - 230.0) / 4.8))
            : min(physTarget, max(72.0, (geo.size.width - 120.0) / 3.9))
        let keyGap: CGFloat = isLandscape ? 14 : 18

        VStack(spacing: 0) {
            // Compact header with back-to-cover button
            HStack {
                Button(action: onTapBackToCover) {
                    HStack(spacing: 5) {
                        Image(systemName: "chevron.left")
                            .font(.system(size: 13, weight: .semibold))
                        Text("返回锁屏")
                            .font(.system(size: 13, weight: .medium))
                    }
                    .foregroundStyle(.white.opacity(0.86))
                    .padding(.horizontal, 12)
                    .padding(.vertical, 7)
                    .glassEffect(.clear.tint(.black.opacity(0.22)).interactive(), in: Capsule())
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()

                Spacer()

                Text(Self.timeFormatter.string(from: ui.now))
                    .font(.system(size: 18, weight: .bold, design: .rounded))
                    .monospacedDigit()
                    .foregroundStyle(.white.opacity(0.90))

                Spacer()

                facePill
            }
            .padding(.horizontal, 24)
            .padding(.top, isLandscape ? 18 : 34)

            Spacer(minLength: 10)

            if !ui.bannerMessage.isEmpty || ui.cooldownSec > 0 {
                HStack(spacing: 7) {
                    Image(systemName: ui.cooldownSec > 0 ? "clock.badge.exclamationmark" : "exclamationmark.triangle.fill")
                        .font(.system(size: 13, weight: .semibold))
                    Text(ui.cooldownSec > 0 ? "已锁定，请 \(ui.cooldownSec) 秒后重试" : ui.bannerMessage)
                        .font(.system(size: 13.5, weight: .medium, design: .rounded))
                }
                .foregroundStyle(.white)
                .padding(.horizontal, 16)
                .padding(.vertical, 8)
                .glassEffect(.clear.tint(Color.red.opacity(0.32)), in: Capsule())
                .padding(.bottom, 12)
            }

            if ui.inputMode == "pin" && ui.pinEnabled && !ui.forceNative {
                pinKeypad(btnDia: btnDia, keyGap: keyGap)
            } else if ui.inputMode == "pattern" && ui.patternEnabled && !ui.forceNative {
                OPDCurtainPatternGrid(hideTrail: ui.hidePattern, disabled: ui.isVerifyingSecret || ui.cooldownSec > 0) { nodes in
                    onSubmitPattern(nodes)
                }
                .frame(width: min(320, shortSide * 0.72), height: min(320, shortSide * 0.72))
            } else {
                nativePasswordBox
            }

            Spacer(minLength: 10)

            // Mode switch bar
            HStack(spacing: 12) {
                if ui.pinEnabled && !ui.forceNative && ui.inputMode != "pin" {
                    modeButton(title: "PIN 码", icon: "number.circle") { onSwitchMode("pin") }
                }
                if ui.patternEnabled && !ui.forceNative && ui.inputMode != "pattern" {
                    modeButton(title: "手势图案", icon: "point.3.connected.trianglepath.dotted") { onSwitchMode("pattern") }
                }
                if ui.inputMode != "native" {
                    modeButton(title: "系统密码", icon: "keyboard") { onSwitchMode("native") }
                }
            }
            .padding(.bottom, isLandscape ? 16 : 26)
        }
    }

    @ViewBuilder
    private func pinKeypad(btnDia: CGFloat, keyGap: CGFloat) -> some View {
        VStack(spacing: 16) {
            HStack(spacing: 16) {
                ForEach(0..<max(4, ui.pinLength), id: \.self) { i in
                    let filled = i < ui.enteredPin.count
                    Circle()
                        .fill(filled ? Color.white : Color.clear)
                        .frame(width: 14, height: 14)
                        .overlay(Circle().strokeBorder(Color.white.opacity(0.85), lineWidth: 1.8))
                        .scaleEffect(filled ? 1.15 : 1.0)
                }
            }
            let rows = [["1","2","3"], ["4","5","6"], ["7","8","9"]]
            VStack(spacing: keyGap) {
                ForEach(0..<3, id: \.self) { r in
                    HStack(spacing: keyGap) {
                        ForEach(rows[r], id: \.self) { d in
                            digitCircle(d, dia: btnDia)
                        }
                    }
                }
                HStack(spacing: keyGap) {
                    Color.clear.frame(width: btnDia, height: btnDia)
                    digitCircle("0", dia: btnDia)
                    Button(action: onDeleteDigit) {
                        Image(systemName: "delete.left")
                            .font(.system(size: btnDia * 0.28, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                            .frame(width: btnDia, height: btnDia)
                            .contentShape(Circle())
                            .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Circle())
                    }
                    .buttonStyle(.plain)
                    .focusEffectDisabled()
                }
            }
        }
    }

    @ViewBuilder
    private func digitCircle(_ digit: String, dia: CGFloat) -> some View {
        Button(action: { onDigit(digit) }) {
            Text(digit)
                .font(.system(size: dia * 0.42, weight: .regular, design: .rounded))
                .foregroundStyle(.white)
                .frame(width: dia, height: dia)
                .contentShape(Circle())
                .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Circle())
                .overlay(Circle().strokeBorder(Color.white.opacity(0.24), lineWidth: 0.8))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
        .disabled(ui.isVerifyingSecret || ui.cooldownSec > 0)
    }

    @ViewBuilder
    private var nativePasswordBox: some View {
        VStack(spacing: 14) {
            Text("输入 \(ui.username) 的系统登录密码")
                .font(.system(size: 15, weight: .semibold, design: .rounded))
                .foregroundStyle(.white.opacity(0.92))
            HStack(spacing: 10) {
                SecureField("系统密码", text: $ui.nativePassword)
                    .textFieldStyle(.plain)
                    .font(.system(size: 16))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 14)
                    .padding(.vertical, 10)
                    .background(RoundedRectangle(cornerRadius: 12, style: .continuous).fill(Color.white.opacity(0.14)))
                    .frame(width: 240)
                    .focused($nativeFieldFocused)
                    .onSubmit { onSubmitNative() }
                    .onAppear {
                        DispatchQueue.main.asyncAfter(deadline: .now() + 0.08) {
                            nativeFieldFocused = true
                        }
                    }
                Button(action: onSubmitNative) {
                    Image(systemName: "arrow.right.circle.fill")
                        .font(.system(size: 30))
                        .foregroundStyle(.white)
                }
                .buttonStyle(.plain)
                .disabled(ui.isVerifyingSecret || ui.nativePassword.isEmpty)
            }
        }
        .padding(22)
        .glassEffect(.clear.tint(.black.opacity(0.24)), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
    }

    @ViewBuilder
    private func modeButton(title: String, icon: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 6) {
                Image(systemName: icon).font(.system(size: 12.5, weight: .semibold))
                Text(title).font(.system(size: 13, weight: .medium, design: .rounded))
            }
            .foregroundStyle(.white.opacity(0.88))
            .padding(.horizontal, 14)
            .padding(.vertical, 8)
            .glassEffect(.clear.tint(.black.opacity(0.22)).interactive(), in: Capsule())
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }
}

// MARK: - Lightweight 3x3 Pattern Grid inside Curtain Drawer

@available(macOS 26.0, *)
private struct OPDCurtainPatternGrid: View {
    let hideTrail: Bool
    let disabled: Bool
    let onComplete: ([Int]) -> Void

    @State private var selected: [Int] = []
    @State private var currentPt: CGPoint? = nil

    var body: some View {
        GeometryReader { geo in
            let side = min(geo.size.width, geo.size.height)
            let pad = side * 0.14
            let step = (side - pad * 2) / 2.0
            let centers: [CGPoint] = (0..<9).map { idx in
                CGPoint(x: pad + CGFloat(idx % 3) * step, y: pad + CGFloat(idx / 3) * step)
            }

            ZStack {
                if !hideTrail && !selected.isEmpty {
                    Path { p in
                        p.move(to: centers[selected[0]])
                        for n in selected.dropFirst() { p.addLine(to: centers[n]) }
                        if let pt = currentPt { p.addLine(to: pt) }
                    }
                    .stroke(Color.white.opacity(0.88), style: StrokeStyle(lineWidth: 5, lineCap: .round, lineJoin: .round))
                }
                ForEach(0..<9, id: \.self) { idx in
                    let active = selected.contains(idx)
                    Circle()
                        .fill(active && !hideTrail ? Color.white : Color.white.opacity(0.22))
                        .frame(width: active ? 22 : 16, height: active ? 22 : 16)
                        .overlay(Circle().strokeBorder(Color.white.opacity(0.75), lineWidth: 1.5))
                        .position(centers[idx])
                }
            }
            .frame(width: side, height: side)
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { v in
                        guard !disabled else { return }
                        currentPt = v.location
                        let hitR = max(24.0, step * 0.34)
                        for idx in 0..<9 {
                            if !selected.contains(idx) {
                                let dx = v.location.x - centers[idx].x
                                let dy = v.location.y - centers[idx].y
                                if hypot(dx, dy) <= hitR {
                                    // Auto-insert unvisited midpoint on 3x3 grid (e.g. 0->2 inserts 1, matching OPDUnlockCore.h)
                                    if let prev = selected.last {
                                        let r0 = prev / 3, c0 = prev % 3
                                        let r1 = idx / 3,  c1 = idx % 3
                                        if ((r0 + r1) % 2 == 0) && ((c0 + c1) % 2 == 0) {
                                            let mid = ((r0 + r1) / 2) * 3 + ((c0 + c1) / 2)
                                            if mid != prev && mid != idx && !selected.contains(mid) {
                                                selected.append(mid)
                                            }
                                        }
                                    }
                                    selected.append(idx)
                                }
                            }
                        }
                    }
                    .onEnded { _ in
                        let nodes = selected
                        selected = []
                        currentPt = nil
                        if !nodes.isEmpty { onComplete(nodes) }
                    }
            )
        }
    }
}

// MARK: - Main 120Hz Curtain Lock Controller

@available(macOS 26.0, *)
@MainActor
final class OPDCurtainLockController: NSObject {
    static let shared = OPDCurtainLockController()

    private let ui = OPDCurtainUIState()
    private var powerState = OPDCurtainPowerState()
    private var velocityTracker = OPDCurtainVelocityTracker(windowSec: 0.055)

    private var window: OPDCurtainWindow?
    private var rotationBackdropWindow: OPDUncroppedBackdropWindow?
    private var rotationBackdropView: OPDCurtainBackdropView?
    private var externalShieldWindows: [NSWindow] = []
    private var canvas: OPDCurtainInteractiveCanvas?
    private weak var touchBridge: OPDTouchBridge?
    private var rotationTransitionGen: UInt64 = 0
    private var rotationTransitionActive: Bool = false
    private var displayLink: CADisplayLink?
    private var clockTimer: Timer?
    private var faceExpireWork: DispatchWorkItem?
    private var graceWork: DispatchWorkItem?
    private var screenParamObserver: NSObjectProtocol?
    private var screenNotifyToken: Int32 = NOTIFY_TOKEN_INVALID
    private var eventTap: CFMachPort?
    private var eventTapSource: CFRunLoopSource?
    private var savedPresentationOptions: NSApplication.PresentationOptions = []
    private var inputEscapeShieldInstalled: Bool = false
    private var savedDockAutoHide: Bool? = nil
    private var dockRestoreWork: DispatchWorkItem? = nil

    // 120Hz direct-drive animation state (never touches SwiftUI @State per frame!)
    private var currentY: Double = 0.0
    private var dragStartOffsetY: Double = 0.0
    private var pendingDragY: Double = 0.0
    private var springVelocity: Double = 0.0
    private var flyOutStiffness: Double = 380.0
    private var flyOutDamping: Double = 39.0
    private var lastDisplayLinkTs: Double = 0.0
    private var dragFrameIntervalsMs: [Double] = []
    private var releaseStartMonoMs: UInt64 = 0
    private var wakeStartMonoMs: UInt64 = 0

    // Face scan & root curtain_unlock synchronization state (testable core coordinators)
    private var lockGeneration: UInt64 = 0
    private var faceScanCoord = OPDCurtainFaceScanCoordinator()
    private var unlockCommitCoord = OPDCurtainUnlockCommitCoordinator()
    private var pendingFaceToken: UInt64 = 0
    private var faceAssetsReady: Bool = false
    private var faceEnabled: Bool = false
    private var faceEnrolled: Bool = false
    private var faceRamArmed: Bool = false

    var isLocked: Bool { powerState.phase != .hidden }

    /// Called once at OPDTouchControl launch so Curtain Lock can subscribe directly to
    /// 120Hz hardware GT9966 touch frames (0x27c6:0x9966) while locked (0% overhead on desktop).
    func attachTouchBridge(_ bridge: OPDTouchBridge) {
        self.touchBridge = bridge
        if isLocked {
            installHardwareTouchObserver()
            _ = bridge.setCurtainLockActive(true)
        } else {
            _ = bridge.setCurtainLockActive(false)
        }
    }

    private func installHardwareTouchObserver() {
        touchBridge?.onCurtainTouchFrame = { [weak self] contactsPtr, count, cancelled in
            guard let self, self.isLocked, !self.powerState.screenOff, let cv = self.canvas else { return }
            var list: [OPDCurtainTouchSample] = []
            if count > 0 {
                list.reserveCapacity(Int(count))
                let buf = UnsafeBufferPointer(start: contactsPtr, count: Int(count))
                for c in buf {
                    list.append(OPDCurtainTouchSample(contactID: c.contactID, normX: c.x, normY: c.y))
                }
            }
            cv.handleHardwareTouchFrame(contacts: list, cancelled: cancelled)
        }
    }

    private func removeHardwareTouchObserver() {
        touchBridge?.onCurtainTouchFrame = nil
    }

    /// Seamless iPadOS-style locked rotation transition invoked from OPDTouchBridge.onRotationWillChange.
    /// Keeps an oversized 2M x 2M full-bleed wallpaper cover on top across SLSSetDisplayRotation +
    /// preserveHiDPIScale so neither desktop pixels nor uncovered black strips ever appear.
    func performLockedRotation(commit: @escaping () -> Void) {
        guard isLocked, let win = window else {
            commit()
            return
        }
        // Screen off or mid-swipe: commit immediately without animating any cover window.
        if powerState.screenOff ||
           powerState.phase == .dragging ||
           powerState.phase == .animatingOut ||
           powerState.phase == .animatingBack {
            commit()
            fitRotationBackdropWindow()
            fitWindowToBuiltinScreen(win)
            return
        }

        rotationTransitionGen &+= 1
        let gen = rotationTransitionGen
        rotationTransitionActive = true

        fitRotationBackdropWindow()
        guard let bg = rotationBackdropWindow else {
            rotationTransitionActive = false
            commit()
            fitWindowToBuiltinScreen(win)
            return
        }

        let topLvl = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.screenSaverWindow)) + 11)
        let baseLvl = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.screenSaverWindow)) + 9)
        rotationBackdropView?.setStaticBlack(false)
        bg.level = topLvl
        bg.alphaValue = 0.0
        bg.orderFrontRegardless()

        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.055
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            bg.animator().alphaValue = 1.0
        }, completionHandler: { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { commit(); return }
                commit()
                guard self.isLocked, let w = self.window else {
                    bg.level = baseLvl
                    bg.alphaValue = 1.0
                    bg.orderOut(nil)
                    return
                }
                // Superseded by a newer rotation while fading in: leave cover window ownership to the newer gen!
                guard self.rotationTransitionGen == gen else { return }
                self.fitRotationBackdropWindow()
                self.fitWindowToBuiltinScreen(w)
                w.layoutIfNeeded()
                w.displayIfNeeded()

                // Allow WindowServer + preserveHiDPIScale + SwiftUI orientation layout to settle (~55ms)
                // while 100% of the screen is seamlessly filled with the wallpaper cover.
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.055) { [weak self] in
                    Task { @MainActor [weak self] in
                        guard let self, self.isLocked, self.rotationTransitionGen == gen, let w2 = self.window else { return }
                        self.fitRotationBackdropWindow()
                        self.fitWindowToBuiltinScreen(w2)
                        w2.layoutIfNeeded()
                        w2.displayIfNeeded()

                        NSAnimationContext.runAnimationGroup({ ctx in
                            ctx.duration = 0.115
                            ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                            bg.animator().alphaValue = 0.0
                        }, completionHandler: { [weak self] in
                            Task { @MainActor [weak self] in
                                guard let self, self.rotationTransitionGen == gen else { return }
                                self.rotationTransitionActive = false
                                bg.level = baseLvl
                                bg.alphaValue = 1.0
                                if self.isLocked, let w3 = self.window,
                                   self.powerState.phase != .dragging,
                                   self.powerState.phase != .animatingOut,
                                   self.powerState.phase != .animatingBack {
                                    bg.order(.below, relativeTo: w3.windowNumber)
                                } else {
                                    bg.orderOut(nil)
                                }
                            }
                        })
                    }
                }
            }
        })
    }

    private func cancelRotationTransitionAndResetBackdrop(orderOut: Bool) {
        rotationTransitionGen &+= 1
        rotationTransitionActive = false
        guard let bg = rotationBackdropWindow else { return }
        bg.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.screenSaverWindow)) + 9)
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.0
            bg.animator().alphaValue = 1.0
        }
        bg.alphaValue = 1.0
        if orderOut {
            bg.orderOut(nil)
        }
    }

    /// Fallback when a user begins swiping up from the very bottom 1-2mm bezel (inside kernel
    /// bottomEdgePx=48px Home Bar band) and the kernel intercepts it as Mission Control (F3/Ctrl+Up)
    /// or Dock Toggle (Cmd+Opt+D). Only triggers when face is ALREADY verified AND a bottom-bezel
    /// upward touch just occurred.
    private func handleBottomBezelUnlockKeyIfEligible() {
        guard isLocked,
              (powerState.phase == .faceVerified || powerState.phase == .dragging || powerState.phase == .animatingBack),
              pendingFaceToken != 0 else { return }
        guard let cv = canvas, cv.touchTracker.hasRecentBottomEdgeCutoff(at: CACurrentMediaTime()) else { return }
        logMetric("swipe_bottom_bezel_hotkey_unlock")
        triggerSpringFlyOffToDesktop(faceToken: pendingFaceToken)
    }

    /// Seamless 120Hz unlock when running on an older kernel without kKbdOpSetCurtainLock and
    /// a 1-finger upward swipe starting in the bottom 6.5% bezel is cut off by bottomEdgePx=48px.
    /// Uses a smooth ~330ms upward glide curve instead of an abrupt snap.
    private func handleBottomBezelSwipeCommit(dy: Double, at timeSec: Double) {
        guard isLocked,
              (powerState.phase == .faceVerified || powerState.phase == .dragging || powerState.phase == .animatingBack),
              pendingFaceToken != 0 else { return }
        let h = Double(max(window?.frame.height ?? 900.0, 320.0))
        currentY = min(currentY, OPDCurtainPhysics.rubberBandY(dy, screenHeight: h))
        logMetric(String(format: "swipe_bottom_bezel_commit dy=%.1f t=%.3f", currentY, timeSec))
        triggerSpringFlyOffToDesktop(faceToken: pendingFaceToken, gentleGlide: true)
    }

    // Dynamic HIServices SPI bridge for zero-flicker Dock autohide snapshot & restore.
    private static let coreDockGetAutoHideFn: (@convention(c) () -> DarwinBoolean)? = {
        guard let h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY),
              let sym = dlsym(h, "CoreDockGetAutoHideEnabled") else { return nil }
        return unsafeBitCast(sym, to: (@convention(c) () -> DarwinBoolean).self)
    }()

    private static let coreDockSetAutoHideFn: (@convention(c) (DarwinBoolean) -> Void)? = {
        guard let h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY),
              let sym = dlsym(h, "CoreDockSetAutoHideEnabled") else { return nil }
        return unsafeBitCast(sym, to: (@convention(c) (DarwinBoolean) -> Void).self)
    }()

    private static func readDockAutoHideEnabled() -> Bool? {
        if let fn = coreDockGetAutoHideFn {
            return fn().boolValue
        }
        CFPreferencesAppSynchronize("com.apple.dock" as CFString)
        if let v = CFPreferencesCopyAppValue("autohide" as CFString, "com.apple.dock" as CFString) as? Bool {
            return v
        }
        return nil
    }

    private static func setDockAutoHideEnabled(_ enabled: Bool) {
        if let fn = coreDockSetAutoHideFn {
            fn(DarwinBoolean(enabled))
        }
    }

    private func restoreDockAutoHideIfMutated(saved: Bool?, tag: String) {
        let now = Self.readDockAutoHideEnabled()
        if let target = OPDCurtainDockGuardPolicy.targetAutoHideToRestore(wasAutoHide: saved, nowAutoHide: now) {
            Self.setDockAutoHideEnabled(target)
            logMetric("dock_autohide_restored tag=\(tag) target=\(target ? 1 : 0)")
        }
    }

    /// Called once at OPDTouchControl launch to subscribe to opd-unlockd's zero-polling screen_wait bridge.
    func startObservingHardwareScreenState() {
        guard screenNotifyToken == NOTIFY_TOKEN_INVALID else { return }
        let status = notify_register_dispatch(
            "org.unixnu.opdunlock.screen-state",
            &screenNotifyToken,
            DispatchQueue.main
        ) { [weak self] token in
            var packed: UInt64 = 0
            notify_get_state(token, &packed)
            let screenOff = (packed & 1) != 0
            let hwEpoch = packed >> 1
            Task { @MainActor in
                self?.handleHardwareScreenEdge(hwEpoch: hwEpoch, screenOff: screenOff)
            }
        }
        if status != NOTIFY_STATUS_OK {
            screenNotifyToken = NOTIFY_TOKEN_INVALID
        }
    }

    private func readCurrentHardwareScreenState() -> (epoch: UInt64, screenOff: Bool) {
        if screenNotifyToken != NOTIFY_TOKEN_INVALID {
            var packed: UInt64 = 0
            if notify_get_state(screenNotifyToken, &packed) == NOTIFY_STATUS_OK && packed != 0 {
                return (packed >> 1, (packed & 1) != 0)
            }
        }
        return (0, false)
    }

    /// Activate Plan B Hot Curtain Lock (called from Power key, Hall lid, idle lock, or UI button).
    /// Returns false if daemon refuses curtain_lock (caller falls back to Path 2B SACSwitchToLoginWindow).
    @discardableResult
    func lockNow(reason: String = "power_key") -> Bool {
        if isLocked { return true }
        startObservingHardwareScreenState()

        // Single atomic RPC: activate root curtain_lock + PROC_EXIT watchdog + fetch fresh status snapshot
        // (1s timeout prevents blocking @MainActor if opd-unlockd is busy; falls back to Path 2B promptly).
        guard let lockResp = OPDUnlockDaemonClient.send(["cmd": "curtain_lock"], timeoutSec: 1),
              (lockResp["ok"] as? Bool) == true else {
            return false
        }
        if lockResp["username"] != nil {
            applyStatusSnapshot(lockResp)
        } else {
            let statusResp = OPDUnlockDaemonClient.send(["cmd": "status"], timeoutSec: 1)
            applyStatusSnapshot(statusResp)
        }

        lockGeneration &+= 1
        let myLockGen = lockGeneration
        faceScanCoord.resetForNewLock()
        unlockCommitCoord.reset()
        pendingFaceToken = 0
        currentY = 0
        dragStartOffsetY = 0
        pendingDragY = 0
        springVelocity = 0
        dragFrameIntervalsMs.removeAll(keepingCapacity: true)

        let hw = readCurrentHardwareScreenState()
        let lockEpoch = (lockResp["epoch"] as? NSNumber)?.uint64Value ?? hw.epoch
        let lockScreenOff = (lockResp["screenOff"] as? Bool) ?? hw.screenOff
        let faceReady = faceEnabled && faceEnrolled && faceRamArmed && faceAssetsReady

        ui.now = Date()
        ui.enteredPin = ""
        ui.nativePassword = ""
        ui.bannerMessage = ""
        ui.isVerifyingSecret = false
        ui.faceStatus = faceReady ? "idle" : (faceEnabled && faceEnrolled && !faceRamArmed ? "need_pin" : "idle")
        ui.faceMessage = faceReady ? "轻点刷脸" : (faceEnabled && faceEnrolled && !faceRamArmed ? "需输入密码以启用面容" : "请输入密码")
        ui.showPinDrawer = !faceReady
        ui.phase = faceReady ? .lockedCoverSheet : .pinDrawer

        ensureWindowAndCanvas()
        guard let win = window, let cv = canvas else { return false }

        // Apply built-in display frame, oversized zero-flash rotation backdrop, cover external DP/HDMI displays,
        // and load wallpaper asynchronously
        fitWindowToBuiltinScreen(win)
        fitRotationBackdropWindow()
        refreshExternalDisplayShields()
        cv.setWallpaperImage(nil)
        loadCurrentWallpaperImageAsync(forLockGen: myLockGen)
        cv.applyGpuTransform(translationY: 0, revealDesktop: false)

        // Snapshot Dock auto-hide BEFORE showing curtain so any kernel bottom-bezel Cmd+Opt+D
        // emitted during lock/swipe can never leave the user's Dock hidden after unlock.
        dockRestoreWork?.cancel()
        dockRestoreWork = nil
        savedDockAutoHide = Self.readDockAutoHideEnabled()

        // Iron Rule #6: Activate input escape shield + 120Hz hardware touch stream + pause kernel
        // direct-touch edge system gestures BEFORE showing curtain (enables full 1:1 bottom-edge swipe!).
        cv.installWindowDragMonitor(for: win)
        installHardwareTouchObserver()
        _ = touchBridge?.setCurtainLockActive(true)
        installInputEscapeShield()
        installScreenParamObserver()

        let out = powerState.onLockActivated(screenOff: lockScreenOff, hwEpoch: lockEpoch, faceReady: faceReady)
        applyPowerOutput(out)

        NSApp.activate(ignoringOtherApps: true)
        rotationBackdropWindow?.orderFrontRegardless()
        win.makeKeyAndOrderFront(nil)
        win.orderFrontRegardless()
        if !out.liveBlurVisible {
            rotationBackdropWindow?.order(.below, relativeTo: win.windowNumber)
        }

        logMetric("curtain_locked reason=\(reason) epoch=\(lockEpoch) screenOff=\(lockScreenOff ? 1 : 0) faceReady=\(faceReady ? 1 : 0) rot=\(currentBuiltinRotationDeg())")

        // If locked interactively while screen stays ON (e.g. UI "立即锁屏" button, NOT power-button sleep),
        // wait 380ms grace before triggering face scan so power-key lock-to-sleep triggers 0 camera wakeups!
        graceWork?.cancel()
        if !lockScreenOff && faceReady {
            let work = DispatchWorkItem { [weak self] in
                Task { @MainActor in
                    guard let self, self.lockGeneration == myLockGen, self.isLocked else { return }
                    let gOut = self.powerState.onInitialGraceElapsed()
                    self.applyPowerOutput(gOut)
                }
            }
            graceWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.38, execute: work)
        }
        return true
    }

    /// Tear down Hot Curtain cleanly if the system transitions externally to LoginWindow / Hard Lock.
    func forceTeardownOnExternalHardLock() {
        guard isLocked else { return }
        lockGeneration &+= 1
        faceScanCoord.invalidateActiveScan()
        unlockCommitCoord.reset()
        pendingFaceToken = 0
        graceWork?.cancel()
        faceExpireWork?.cancel()
        let out = powerState.onUnlockedAndDismissed()
        ui.phase = .hidden
        applyPowerOutput(out)
        logMetric("curtain_torn_down_external_hard_lock")
    }

    private func handleHardwareScreenEdge(hwEpoch: UInt64, screenOff: Bool) {
        guard isLocked else { return }
        if screenOff {
            // If root opd-unlockd ALREADY confirmed unlock before screenOff arrived, finish dismissing
            // immediately instead of reverting to a zombie locked curtain while root is unlocked!
            if unlockCommitCoord.onScreenOff() == .finalizeDismissImmediately {
                logMetric("screen_off_after_root_unlock_dismiss epoch=\(hwEpoch)")
                completeUnlockDismissAlreadyClearedInDaemon()
                return
            }
            // Iron Rule #2: Immediate "Three Zeros"
            graceWork?.cancel()
            faceExpireWork?.cancel()
            canvas?.cancelActiveTracking()
            faceScanCoord.invalidateActiveScan()
            pendingFaceToken = 0
            currentY = 0
            dragStartOffsetY = 0
            pendingDragY = 0
            springVelocity = 0
            let out = powerState.onScreenOff(hwEpoch: hwEpoch)
            ui.phase = powerState.phase
            ui.showPinDrawer = (powerState.phase == .pinDrawer)
            if ui.faceStatus == "verified" || ui.faceStatus == "scanning" {
                ui.faceStatus = "idle"
                ui.faceMessage = "轻点刷脸"
            }
            applyPowerOutput(out)
            logMetric("screen_off epoch=\(hwEpoch) opaque=1 clock=0 displayLink=0 camCancel=1")
        } else {
            // Iron Rule #1: Real OLED hardware wake edge (immune to DarkWake!)
            wakeStartMonoMs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000
            let faceReady = faceEnabled && faceEnrolled && faceRamArmed && faceAssetsReady
            let out = powerState.onHardwareWake(hwEpoch: hwEpoch, faceReady: faceReady)
            ui.phase = powerState.phase
            ui.now = Date()
            if !faceReady {
                ui.showPinDrawer = true
            }
            applyPowerOutput(out)
            logMetric("screen_wake epoch=\(hwEpoch) autoScan=\(out.shouldStartFaceScan ? 1 : 0) rot=\(currentBuiltinRotationDeg())")
        }
    }

    private func applyPowerOutput(_ out: OPDCurtainPowerOutput) {
        if let win = window {
            if win.isOpaque != out.windowOpaque {
                win.isOpaque = out.windowOpaque
            }
            win.backgroundColor = out.staticBlackCover ? .black : (out.windowOpaque ? .black : .clear)
            rotationBackdropView?.setStaticBlack(out.staticBlackCover)
            // Keep oversized wallpaper rotation backdrop mounted beneath Curtain whenever resting opaque,
            // and hide it the instant drag reveals the live desktop underneath (cancelling any mid-rotation cover).
            if out.shouldOrderOut || out.liveBlurVisible {
                cancelRotationTransitionAndResetBackdrop(orderOut: true)
            } else if out.staticBlackCover {
                cancelRotationTransitionAndResetBackdrop(orderOut: false)
                rotationBackdropWindow?.order(.below, relativeTo: win.windowNumber)
            } else if !rotationTransitionActive, let bg = rotationBackdropWindow {
                bg.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.screenSaverWindow)) + 9)
                bg.alphaValue = 1.0
                bg.order(.below, relativeTo: win.windowNumber)
            }
        }
        canvas?.setStaticBlackCover(out.staticBlackCover)
        if !out.liveBlurVisible && !out.staticBlackCover {
            canvas?.applyGpuTransform(translationY: 0, revealDesktop: false)
        }

        if out.displayLinkActive {
            attachDisplayLinkIfNeeded()
        } else {
            detachDisplayLink()
        }

        if out.clockTimerActive {
            startClockTimerIfNeeded()
        } else {
            stopClockTimer()
        }

        if out.shouldCancelFaceScan {
            cancelFaceScanAsync()
        }
        if out.shouldStartFaceScan {
            startFaceScan(reason: "hw_wake")
        }
        if out.shouldOrderOut {
            finalizeHideCurtain()
        }
    }

    // MARK: - On-Demand 120Hz CADisplayLink (Iron Rule #5)

    private func attachDisplayLinkIfNeeded() {
        guard displayLink == nil, let win = window else { return }
        let link = win.displayLink(target: self, selector: #selector(onDisplayLinkTick(_:)))
        lastDisplayLinkTs = 0
        link.add(to: .main, forMode: .common)
        displayLink = link
    }

    private func detachDisplayLink() {
        guard let link = displayLink else { return }
        link.invalidate()
        displayLink = nil
        lastDisplayLinkTs = 0
    }

    @objc private func onDisplayLinkTick(_ link: CADisplayLink) {
        let ts = link.timestamp
        if lastDisplayLinkTs > 0 {
            let dtMs = (ts - lastDisplayLinkTs) * 1000.0
            if dtMs > 0.5 && dtMs < 200.0 {
                dragFrameIntervalsMs.append(dtMs)
            }
        }
        let dt = (lastDisplayLinkTs > 0) ? (ts - lastDisplayLinkTs) : (1.0 / 120.0)
        lastDisplayLinkTs = ts

        let h = Double(max(window?.frame.height ?? 900.0, 320.0))

        switch powerState.phase {
        case .dragging:
            currentY = OPDCurtainPhysics.rubberBandY(pendingDragY, screenHeight: h)
            canvas?.applyGpuTransform(translationY: currentY, revealDesktop: true)

        case .animatingOut:
            let targetY = -h - 24.0
            let (nx, nv, settled) = OPDCurtainPhysics.stepSpring(
                position: currentY,
                velocity: springVelocity,
                target: targetY,
                stiffness: flyOutStiffness,
                damping: flyOutDamping,
                dt: dt,
                posEpsilon: 12.0,
                velEpsilon: 60.0
            )
            currentY = nx
            springVelocity = nv
            canvas?.applyGpuTransform(translationY: currentY, revealDesktop: true)

            if settled || currentY <= -h * 0.96 {
                // Only finalize desktop reveal once root opd-unlockd has confirmed curtain_unlock!
                switch unlockCommitCoord.onFlyOffReachedTop() {
                case .finalizeDismissImmediately:
                    finalizeCommittedFaceDismiss()
                case .bounceBack:
                    bounceBackAfterUnlockCommitFailure()
                case .waitForRpc, .none:
                    // RPC still in flight (rare; usually <2ms vs 220ms spring): pause displayLink and wait for RPC reply.
                    detachDisplayLink()
                }
            }

        case .animatingBack:
            let (nx, nv, settled) = OPDCurtainPhysics.stepSpring(
                position: currentY,
                velocity: springVelocity,
                target: 0.0,
                stiffness: 420.0,
                damping: 36.0,
                dt: dt,
                posEpsilon: 0.8,
                velEpsilon: 15.0
            )
            // Never overshoot past y=0 downward while bouncing back (prevents exposing top strip of desktop!)
            currentY = min(0.0, nx)
            springVelocity = (nx > 0.0) ? 0.0 : nv
            let isSettled = settled || (nx >= 0.0 && abs(nv) <= 15.0)
            canvas?.applyGpuTransform(translationY: currentY, revealDesktop: !isSettled)
            if isSettled {
                currentY = 0
                springVelocity = 0
                var out = powerState.onSpringBackCompleted()
                if pendingFaceToken == 0 {
                    out = powerState.onFaceVerifiedExpired()
                }
                ui.phase = powerState.phase
                applyPowerOutput(out)
                logMetric("swipe_bounce_back_ok opaque=1 displayLink=0")
            }

        default:
            detachDisplayLink()
        }
    }

    // MARK: - Swipe Drag Lifecycle

    private func handleSwipeDragBegan(at timeSec: Double, source: String) {
        // Preserve currentY if re-grabbing mid-bounce (.animatingBack) so curtain never teleports!
        dragStartOffsetY = currentY
        pendingDragY = currentY
        velocityTracker.reset()
        velocityTracker.addSample(timeSec: timeSec, y: currentY)
        dragFrameIntervalsMs.removeAll(keepingCapacity: true)
        let out = powerState.onSwipeDragBegan()
        // Intentionally do NOT mutate @Published ui.phase during 120Hz drag/spring (0 SwiftUI layout passes!)
        applyPowerOutput(out)
        logMetric(String(format: "swipe_drag_began src=%@ y0=%.1f", source, currentY))
    }

    private func handleSwipeDragMoved(rawDy: Double, at timeSec: Double) {
        let totalY = dragStartOffsetY + rawDy
        pendingDragY = totalY
        velocityTracker.addSample(timeSec: timeSec, y: totalY)
    }

    private func handleSwipeDragEnded(rawDy: Double, at timeSec: Double, source: String, cancelled: Bool) {
        let h = Double(max(window?.frame.height ?? 900.0, 320.0))
        let totalY = dragStartOffsetY + rawDy
        pendingDragY = totalY
        let clampedY = OPDCurtainPhysics.rubberBandY(totalY, screenHeight: h)
        let vy: Double
        let commit: Bool
        if cancelled {
            // Preserve live currentY with zero synthetic velocity spike and NEVER commit a cancelled drag!
            currentY = min(0.0, currentY)
            vy = 0.0
            commit = false
            springVelocity = 0.0
        } else {
            // Update currentY immediately so sub-frame (<8.3ms) fast flicks use true drag distance!
            currentY = clampedY
            velocityTracker.addSample(timeSec: timeSec, y: totalY)
            vy = velocityTracker.velocityPtPerSec()
            commit = (pendingFaceToken != 0) &&
                OPDCurtainPhysics.shouldCommitDismiss(translationY: currentY, velocityY: vy, screenHeight: h)
            flyOutStiffness = 380.0
            flyOutDamping = 39.0
            springVelocity = commit ? min(vy, -950.0) : min(max(vy, -1200.0), 600.0)
        }
        releaseStartMonoMs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000
        let out = powerState.onSwipeReleased(commitDismiss: commit)
        logMetric(String(format: "swipe_drag_end src=%@ dy=%.1f vy=%.1f h=%.0f cancel=%d commit=%d",
                         source, currentY, vy, h, cancelled ? 1 : 0, commit ? 1 : 0))
        if commit {
            beginFaceUnlockCommitRpc(token: pendingFaceToken)
        }
        applyPowerOutput(out)
    }

    /// Subtle iOS-style upward bounce hint when tapping the Home Indicator after face verified,
    /// inviting a real 1:1 upward swipe anywhere on the screen instead of tap-to-auto-open.
    private func triggerGentleSwipeHintBounce() {
        guard powerState.phase == .faceVerified else { return }
        currentY = -28.0
        springVelocity = -180.0
        _ = powerState.onSwipeDragBegan()
        let out = powerState.onSwipeReleased(commitDismiss: false)
        applyPowerOutput(out)
    }

    /// Programmatic smooth 120Hz fly-off (for external keyboard Enter/Space or old-kernel bottom-bezel fallback).
    private func triggerSpringFlyOffToDesktop(faceToken: UInt64, gentleGlide: Bool = false) {
        let phase = powerState.phase
        guard (phase == .faceVerified || phase == .dragging || phase == .animatingBack),
              faceToken != 0 else {
            return
        }
        pendingFaceToken = faceToken
        dragFrameIntervalsMs.removeAll(keepingCapacity: true)
        releaseStartMonoMs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000
        if gentleGlide {
            flyOutStiffness = 185.0
            flyOutDamping = 27.5
            springVelocity = -820.0
        } else {
            flyOutStiffness = 380.0
            flyOutDamping = 39.0
            springVelocity = -1850.0
        }
        if phase != .dragging {
            _ = powerState.onSwipeDragBegan()
        }
        let out = powerState.onSwipeReleased(commitDismiss: true)
        beginFaceUnlockCommitRpc(token: faceToken)
        applyPowerOutput(out)
    }

    /// Sends root curtain_unlock immediately at release (t=0ms of the ~220ms spring fly-off)
    /// so root state is ALREADY unlocked before the curtain clears the top edge, and bounces back
    /// cleanly if the daemon ever rejects the token (zero root/UI desync!).
    private func beginFaceUnlockCommitRpc(token: UInt64) {
        guard token != 0 else {
            let action = unlockCommitCoord.onRpcReply(
                ok: false,
                isScreenOff: powerState.screenOff,
                isAnimatingOut: powerState.phase == .animatingOut
            )
            if action == .bounceBack {
                bounceBackAfterUnlockCommitFailure()
            }
            return
        }
        let myLockGen = lockGeneration
        unlockCommitCoord.beginRpc()
        pendingFaceToken = 0
        faceExpireWork?.cancel()

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let resp = OPDUnlockDaemonClient.send(["cmd": "curtain_unlock", "faceToken": token], timeoutSec: 3)
            let ok = (resp?["ok"] as? Bool) == true
            Task { @MainActor [weak self] in
                guard let self, self.lockGeneration == myLockGen, self.isLocked else { return }
                let action = self.unlockCommitCoord.onRpcReply(
                    ok: ok,
                    isScreenOff: self.powerState.screenOff,
                    isAnimatingOut: self.powerState.phase == .animatingOut
                )
                switch action {
                case .finalizeDismissImmediately:
                    self.finalizeCommittedFaceDismiss()
                case .bounceBack:
                    self.logMetric("curtain_unlock_rejected_bounce_back")
                    self.bounceBackAfterUnlockCommitFailure()
                case .none, .waitForRpc:
                    break
                }
            }
        }
    }

    private func finalizeCommittedFaceDismiss() {
        let nowMs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000
        let releaseMs = (releaseStartMonoMs > 0 && nowMs >= releaseStartMonoMs) ? (nowMs - releaseStartMonoMs) : 0
        let m = OPDCurtainMetricsCalc.summarize(frameIntervalsMs: dragFrameIntervalsMs)
        logMetric(String(format: "swipe_dismiss_ok release_to_desktop_ms=%llu frames=%d fps=%.1f p50=%.2fms p95=%.2fms p99=%.2fms dropped=%d",
                         releaseMs, m.frameCount, m.avgFps, m.p50Ms, m.p95Ms, m.p99Ms, m.droppedFramesOver10Ms))
        completeUnlockDismissAlreadyClearedInDaemon()
    }

    private func bounceBackAfterUnlockCommitFailure() {
        guard powerState.phase == .animatingOut else { return }
        springVelocity = 600.0
        ui.faceStatus = "idle"
        ui.faceMessage = "已过期，请轻点重新刷脸或输密码"
        let out = powerState.onUnlockCommitFailed()
        ui.phase = powerState.phase
        applyPowerOutput(out)
    }

    private func completeUnlockDismissAlreadyClearedInDaemon() {
        pendingFaceToken = 0
        unlockCommitCoord.reset()
        faceExpireWork?.cancel()
        graceWork?.cancel()
        let out = powerState.onUnlockedAndDismissed()
        ui.phase = .hidden
        applyPowerOutput(out)
    }

    private func finalizeHideCurtain() {
        let preLockDockAutoHide = savedDockAutoHide
        let myLockGen = lockGeneration
        savedDockAutoHide = nil
        _ = touchBridge?.setCurtainLockActive(false)
        removeHardwareTouchObserver()
        canvas?.removeWindowDragMonitor()
        detachDisplayLink()
        stopClockTimer()
        removeInputEscapeShield()
        removeScreenParamObserver()
        closeExternalDisplayShields()
        cancelRotationTransitionAndResetBackdrop(orderOut: true)
        rotationBackdropView?.setWallpaperCG(nil)
        window?.orderOut(nil)
        canvas?.setWallpaperImage(nil)
        ui.enteredPin = ""
        ui.nativePassword = ""
        ui.bannerMessage = ""
        ui.isVerifyingSecret = false

        // Restore Dock auto-hide immediately if a bottom-bezel Cmd+Opt+D flipped it while locked,
        // and run bounded delayed checks (+350ms and +750ms) for any late kernel HID hotkey packet
        // if the user lifted their thumb after the 200ms curtain fly-off finished.
        restoreDockAutoHideIfMutated(saved: preLockDockAutoHide, tag: "unlock")
        dockRestoreWork?.cancel()
        if let saved = preLockDockAutoHide {
            let work = DispatchWorkItem { [weak self] in
                Task { @MainActor [weak self] in
                    guard let self, !self.isLocked, self.lockGeneration == myLockGen else { return }
                    self.restoreDockAutoHideIfMutated(saved: saved, tag: "unlock_delayed_350ms")
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.40) { [weak self] in
                        Task { @MainActor [weak self] in
                            guard let self, !self.isLocked, self.lockGeneration == myLockGen else { return }
                            self.restoreDockAutoHideIfMutated(saved: saved, tag: "unlock_delayed_750ms")
                        }
                    }
                }
            }
            dockRestoreWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: work)
        }
    }

    // MARK: - Face Recognition RPC

    private func startFaceScan(reason: String) {
        guard isLocked, !powerState.screenOff else { return }
        guard faceEnabled && faceEnrolled && faceRamArmed && faceAssetsReady else { return }
        guard let ticket = faceScanCoord.beginScan(isHardwareWake: reason == "hw_wake") else {
            return
        }
        let myLockGen = lockGeneration
        let dispRot = currentBuiltinRotationDeg()
        ui.faceStatus = "scanning"
        ui.faceMessage = "正在识别面容..."
        let scanStartMs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            // 8s socket timeout > daemon's 4.8s + 0.5s reap deadline so client never drops real verdicts.
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "verify_face",
                "displayRotDeg": dispRot,
            ], timeoutSec: 8)
            Task { @MainActor [weak self] in
                guard let self else { return }
                let decision = self.faceScanCoord.completeScan(
                    ticket,
                    canRetryNow: self.lockGeneration == myLockGen && self.isLocked && !self.powerState.screenOff
                )
                if decision.shouldStartWakeRetry {
                    self.startFaceScan(reason: "hw_wake_retry")
                    return
                }
                guard decision.isCurrentValid, self.lockGeneration == myLockGen, self.isLocked, !self.powerState.screenOff else { return }

                let ok = (resp?["ok"] as? Bool) == true
                let tokNum = (resp?["faceToken"] as? NSNumber)?.uint64Value ?? 0
                if ok && tokNum != 0 {
                    self.pendingFaceToken = tokNum
                    let nowMs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000
                    let fromWake = (self.wakeStartMonoMs > 0 && nowMs >= self.wakeStartMonoMs) ? (nowMs - self.wakeStartMonoMs) : (nowMs - scanStartMs)
                    let scanMs = (nowMs >= scanStartMs) ? (nowMs - scanStartMs) : 0
                    self.ui.faceStatus = "verified"
                    self.ui.faceMessage = "已识别面容 · 向上轻扫以解锁"
                    self.ui.showPinDrawer = false
                    let out = self.powerState.onFaceVerified()
                    self.ui.phase = self.powerState.phase
                    self.applyPowerOutput(out)
                    self.logMetric("face_verified_ok reason=\(reason) wake_to_verified_ms=\(fromWake) scan_ms=\(scanMs) rot=\(dispRot)")

                    // 30s auto-expiry if user does not swipe up
                    self.faceExpireWork?.cancel()
                    let exp = DispatchWorkItem { [weak self] in
                        Task { @MainActor in
                            guard let self, self.lockGeneration == myLockGen,
                                  self.powerState.phase == .faceVerified else { return }
                            self.pendingFaceToken = 0
                            let eOut = self.powerState.onFaceVerifiedExpired()
                            self.ui.phase = self.powerState.phase
                            self.ui.faceStatus = "idle"
                            self.ui.faceMessage = "已过期，轻点重新刷脸"
                            self.applyPowerOutput(eOut)
                        }
                    }
                    self.faceExpireWork = exp
                    DispatchQueue.main.asyncAfter(deadline: .now() + 30.0, execute: exp)
                } else {
                    let err = (resp?["error"] as? String) ?? "timeout"
                    let armed = (resp?["faceRamArmed"] as? Bool) ?? true
                    if err == "system_password_changed" {
                        self.faceRamArmed = false
                        self.ui.forceNative = true
                        self.ui.inputMode = "native"
                        self.ui.faceStatus = "need_pin"
                        self.ui.faceMessage = "系统密码已变更，请输入系统密码"
                        self.ui.bannerMessage = "请使用系统登录密码解锁"
                        self.ui.showPinDrawer = true
                        let pOut = self.powerState.onShowPinDrawer()
                        self.ui.phase = self.powerState.phase
                        self.applyPowerOutput(pOut)
                    } else if !armed || err == "face_requires_pin_first" || err == "locked_out" {
                        self.faceRamArmed = false
                        self.ui.faceStatus = "need_pin"
                        self.ui.faceMessage = "需输入密码以重新启用面容"
                        self.ui.showPinDrawer = true
                        let pOut = self.powerState.onShowPinDrawer()
                        self.ui.phase = self.powerState.phase
                        self.applyPowerOutput(pOut)
                    } else if err == "spoof" {
                        self.ui.faceStatus = "spoof"
                        self.ui.faceMessage = "未通过活体检测，请输密码"
                    } else if err == "screen_off" || err == "cancelled" {
                        self.ui.faceStatus = "idle"
                        self.ui.faceMessage = "轻点刷脸"
                    } else {
                        self.ui.faceStatus = "failed"
                        self.ui.faceMessage = "未能识别，轻点重试"
                    }
                    self.logMetric("face_verify_fail reason=\(reason) err=\(err) armed=\(armed ? 1 : 0)")
                }
            }
        }
    }

    private func cancelFaceScanAsync() {
        guard faceScanCoord.isInFlight else { return }
        DispatchQueue.global(qos: .userInitiated).async {
            _ = OPDUnlockDaemonClient.send(["cmd": "cancel_face"])
        }
    }

    private func pingCurtainTouchAsync() {
        DispatchQueue.global(qos: .utility).async {
            _ = OPDUnlockDaemonClient.send(["cmd": "curtain_touch_ping"])
        }
    }

    // MARK: - PIN / Pattern / Native Secret Verification inside Curtain

    private func handlePinDigit(_ digit: String) {
        pingCurtainTouchAsync()
        guard !ui.isVerifyingSecret, ui.cooldownSec <= 0, !ui.forceNative else { return }
        if ui.enteredPin.count < max(4, ui.pinLength) {
            ui.enteredPin.append(digit)
        }
        if ui.enteredPin.count >= max(4, ui.pinLength) {
            let pin = ui.enteredPin
            let myLockGen = lockGeneration
            ui.isVerifyingSecret = true
            DispatchQueue.global(qos: .userInitiated).async { [weak self] in
                let resp = OPDUnlockDaemonClient.send(["cmd": "verify_pin", "secret": pin])
                Task { @MainActor [weak self] in
                    self?.handleSecretVerifyResult(resp, clearPin: true, lockGen: myLockGen)
                }
            }
        }
    }

    private func handlePatternSubmit(_ nodes: [Int]) {
        pingCurtainTouchAsync()
        guard !ui.isVerifyingSecret, ui.cooldownSec <= 0, !ui.forceNative else { return }
        if nodes.count < 4 {
            ui.bannerMessage = "至少连接 4 个点"
            return
        }
        let pat = nodes.map(String.init).joined(separator: "-")
        let myLockGen = lockGeneration
        ui.isVerifyingSecret = true
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let resp = OPDUnlockDaemonClient.send(["cmd": "verify_pattern", "secret": pat])
            Task { @MainActor [weak self] in
                self?.handleSecretVerifyResult(resp, clearPin: false, lockGen: myLockGen)
            }
        }
    }

    private func handleNativeSubmit() {
        pingCurtainTouchAsync()
        guard !ui.isVerifyingSecret, !ui.nativePassword.isEmpty else { return }
        let user = ui.username
        let pw = ui.nativePassword
        let myLockGen = lockGeneration
        ui.isVerifyingSecret = true
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "verify_native",
                "username": user,
                "password": pw,
            ])
            Task { @MainActor [weak self] in
                self?.handleSecretVerifyResult(resp, clearPin: false, clearNative: true, lockGen: myLockGen)
            }
        }
    }

    private func handleSecretVerifyResult(_ resp: [String: Any]?, clearPin: Bool, clearNative: Bool = false, lockGen: UInt64) {
        guard self.lockGeneration == lockGen, self.isLocked else { return }
        if (resp?["ok"] as? Bool) == true {
            faceRamArmed = true
            pendingFaceToken = 0
            // Root opd-unlockd already deactivated curtain_lock on verify_pin/pattern/native success!
            // If display turned off while RPC was in flight, dismiss immediately (never leave zombie curtain!).
            if unlockCommitCoord.markRootAlreadyUnlocked(isScreenOff: powerState.screenOff) == .finalizeDismissImmediately {
                logMetric("curtain_secret_unlock_ok_screenoff_dismiss")
                completeUnlockDismissAlreadyClearedInDaemon()
                return
            }
            // Keep SwiftUI 100% frozen during 120Hz GPU spring fly-off (fields cleared in finalizeHideCurtain!).
            dragFrameIntervalsMs.removeAll(keepingCapacity: true)
            releaseStartMonoMs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000
            flyOutStiffness = 380.0
            flyOutDamping = 39.0
            springVelocity = -2100.0
            _ = powerState.onFaceVerified()
            _ = powerState.onSwipeDragBegan()
            let flyOut = powerState.onSwipeReleased(commitDismiss: true)
            applyPowerOutput(flyOut)
            logMetric("curtain_secret_unlock_ok")
            return
        }
        ui.isVerifyingSecret = false
        if clearPin { ui.enteredPin = "" }
        if clearNative { ui.nativePassword = "" }
        let err = (resp?["error"] as? String) ?? "wrong_secret"
        let cd = (resp?["cooldownRemaining"] as? Int) ?? 0
        let forceNat = (resp?["forceNativePassword"] as? Bool) ?? false
        ui.cooldownSec = cd
        if forceNat || err == "system_password_changed" {
            ui.forceNative = true
            ui.inputMode = "native"
            ui.bannerMessage = "请使用系统登录密码解锁"
        } else if cd > 0 {
            ui.bannerMessage = "已锁定，请 \(cd) 秒后重试"
        } else if err == "wrong_password" {
            ui.bannerMessage = "系统密码错误，请重试"
        } else {
            ui.bannerMessage = "验证失败，请重试"
        }
    }

    // MARK: - Window, Display Rotation, Clock Timer, and Shortcut Containment

    private func ensureWindowAndCanvas() {
        if window != nil && canvas != nil { return }
        let frame = opdBuiltinNSScreen()?.frame ?? NSScreen.main?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let win = OPDCurtainWindow(
            contentRect: frame,
            styleMask: [.borderless],
            backing: .buffered,
            defer: false
        )
        win.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.screenSaverWindow)) + 10)
        win.collectionBehavior = [.canJoinAllSpaces, .stationary, .fullScreenAuxiliary, .ignoresCycle]
        win.isReleasedWhenClosed = false
        win.hasShadow = false
        win.hidesOnDeactivate = false
        win.isOpaque = true
        win.backgroundColor = .black

        win.onKeyEvent = { [weak self] event in
            guard let self, self.isLocked else { return false }
            self.pingCurtainTouchAsync()
            var mods = OPDCurtainKeyModifiers()
            if event.modifierFlags.contains(.command) { mods.insert(.command) }
            if event.modifierFlags.contains(.control) { mods.insert(.control) }
            if event.modifierFlags.contains(.option)  { mods.insert(.option) }
            if event.modifierFlags.contains(.shift)   { mods.insert(.shift) }
            if OPDCurtainShortcutFilter.shouldSwallow(keyCode: event.keyCode, modifiers: mods) {
                return true
            }
            if self.ui.showPinDrawer && self.ui.inputMode == "pin" {
                if let ch = event.charactersIgnoringModifiers, ch.count == 1,
                   let scalar = ch.unicodeScalars.first, scalar.value >= 48 && scalar.value <= 57 {
                    self.handlePinDigit(ch)
                    return true
                }
                if event.keyCode == 51 && !self.ui.enteredPin.isEmpty {
                    self.ui.enteredPin.removeLast()
                    return true
                }
            }
            if self.powerState.phase == .faceVerified && (event.keyCode == 36 || event.keyCode == 49) {
                // Enter / Space opens verified curtain cleanly for keyboard users
                self.triggerSpringFlyOffToDesktop(faceToken: self.pendingFaceToken)
                return true
            }
            return self.ui.inputMode != "native"
        }

        let cv = OPDCurtainInteractiveCanvas(frame: NSRect(origin: .zero, size: frame.size))
        cv.canStartSwipeDrag = { [weak self] in
            guard let self else { return false }
            return self.powerState.phase == .faceVerified || self.powerState.phase == .animatingBack
        }
        cv.canSwipeUpToPin = { [weak self] in
            guard let self else { return false }
            return self.powerState.phase == .lockedCoverSheet && !self.ui.showPinDrawer
        }
        cv.onTouchPing = { [weak self] in self?.pingCurtainTouchAsync() }
        cv.onSwipeDragBegan = { [weak self] t, src in self?.handleSwipeDragBegan(at: t, source: src) }
        cv.onSwipeDragMoved = { [weak self] dy, t in self?.handleSwipeDragMoved(rawDy: dy, at: t) }
        cv.onSwipeDragEnded = { [weak self] dy, t, src, cancelled in self?.handleSwipeDragEnded(rawDy: dy, at: t, source: src, cancelled: cancelled) }
        cv.onBottomBezelSwipeCommit = { [weak self] dy, t in self?.handleBottomBezelSwipeCommit(dy: dy, at: t) }
        cv.onSwipeUpToPin = { [weak self] in
            guard let self else { return }
            self.pingCurtainTouchAsync()
            self.faceExpireWork?.cancel()
            self.pendingFaceToken = 0
            self.ui.faceStatus = "idle"
            self.ui.faceMessage = "轻点刷脸"
            self.ui.showPinDrawer = true
            let out = self.powerState.onShowPinDrawer()
            self.ui.phase = self.powerState.phase
            self.applyPowerOutput(out)
        }

        let coverView = OPDCurtainCoverSheetView(
            ui: ui,
            onTapFaceRetry: { [weak self] in
                self?.pingCurtainTouchAsync()
                self?.startFaceScan(reason: "manual_tap")
            },
            onTapQuickOpen: { [weak self] in
                guard let self, self.powerState.phase == .faceVerified else { return }
                self.triggerGentleSwipeHintBounce()
            },
            onTapShowPin: { [weak self] in
                guard let self else { return }
                self.pingCurtainTouchAsync()
                self.faceExpireWork?.cancel()
                self.pendingFaceToken = 0
                self.ui.faceStatus = "idle"
                self.ui.faceMessage = "轻点刷脸"
                self.ui.showPinDrawer = true
                let out = self.powerState.onShowPinDrawer()
                self.ui.phase = self.powerState.phase
                self.applyPowerOutput(out)
            },
            onTapBackToCover: { [weak self] in
                guard let self else { return }
                self.pingCurtainTouchAsync()
                self.ui.showPinDrawer = false
                let bOut = self.powerState.onBackToCoverSheet()
                self.ui.phase = self.powerState.phase
                self.applyPowerOutput(bOut)
                if self.faceEnabled && self.faceEnrolled && self.faceRamArmed && self.faceAssetsReady {
                    self.startFaceScan(reason: "back_to_cover")
                }
            },
            onDigit: { [weak self] d in self?.handlePinDigit(d) },
            onDeleteDigit: { [weak self] in
                self?.pingCurtainTouchAsync()
                if let s = self, !s.ui.enteredPin.isEmpty { s.ui.enteredPin.removeLast() }
            },
            onSubmitPattern: { [weak self] nodes in self?.handlePatternSubmit(nodes) },
            onSubmitNative: { [weak self] in self?.handleNativeSubmit() },
            onSwitchMode: { [weak self] m in
                self?.pingCurtainTouchAsync()
                self?.ui.inputMode = m
            }
        )
        cv.mountCoverSheet(coverView)
        win.contentView = cv
        win.shouldSwallowPointerEvent = { [weak cv] event in
            cv?.shouldSwallowAppKitPointerEvent(event) ?? false
        }
        self.window = win
        self.canvas = cv
    }

    private func resolveCurrentBuiltinScreenFrame() -> NSRect {
        let builtinId = opdResolveBuiltinDisplayID()
        let scrFrame = opdBuiltinNSScreen()?.frame ?? NSScreen.main?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let cgBounds = CGDisplayBounds(builtinId)
        if cgBounds.width >= 320 && cgBounds.height >= 320 {
            if abs(cgBounds.width - scrFrame.width) > 1.0 || abs(cgBounds.height - scrFrame.height) > 1.0 {
                // Immediately after SLSSetDisplayRotation, CGDisplayBounds already reflects the new
                // orientation while NSScreen.screens may still lag by 1-2 frames!
                return NSRect(origin: scrFrame.origin, size: cgBounds.size)
            }
        }
        return scrFrame
    }

    private func fitWindowToBuiltinScreen(_ win: NSWindow) {
        let f = resolveCurrentBuiltinScreenFrame()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        win.setFrame(f, display: true, animate: false)
        canvas?.frame = NSRect(origin: .zero, size: f.size)
        canvas?.syncSubtreeFrames()
        CATransaction.commit()
    }

    private func fitRotationBackdropWindow() {
        let f = resolveCurrentBuiltinScreenFrame()
        let r = OPDCurtainRotationShield.backdropRect(
            originX: Double(f.origin.x),
            originY: Double(f.origin.y),
            width: Double(f.width),
            height: Double(f.height)
        )
        let rect = NSRect(x: r.x, y: r.y, width: r.width, height: r.height)
        if rotationBackdropWindow == nil {
            let bg = OPDUncroppedBackdropWindow(contentRect: rect, styleMask: [.borderless], backing: .buffered, defer: false)
            bg.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.screenSaverWindow)) + 9)
            bg.collectionBehavior = [.canJoinAllSpaces, .stationary, .fullScreenAuxiliary, .ignoresCycle]
            bg.isOpaque = true
            bg.backgroundColor = NSColor(calibratedRed: 0.05, green: 0.08, blue: 0.15, alpha: 1.0)
            bg.hasShadow = false
            bg.ignoresMouseEvents = true
            bg.isReleasedWhenClosed = false
            let view = OPDCurtainBackdropView(frame: NSRect(origin: .zero, size: rect.size))
            view.setWallpaperCG(canvas?.sourceWallpaperCG)
            view.setStaticBlack(powerState.screenOff)
            bg.contentView = view
            rotationBackdropWindow = bg
            rotationBackdropView = view
        } else {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            rotationBackdropWindow?.setFrame(rect, display: true, animate: false)
            rotationBackdropView?.frame = NSRect(origin: .zero, size: rect.size)
            rotationBackdropView?.layout()
            CATransaction.commit()
        }
    }

    // Iron Rule #6: Cover all external USB-C DP/HDMI displays with opaque blackout shields while locked.
    private func refreshExternalDisplayShields() {
        closeExternalDisplayShields()
        let builtinId = opdResolveBuiltinDisplayID()
        let lvl = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.screenSaverWindow)) + 10)
        for scr in NSScreen.screens {
            let num = (scr.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value ?? 0
            if num == builtinId { continue }
            let shield = NSWindow(contentRect: scr.frame, styleMask: [.borderless], backing: .buffered, defer: false)
            shield.level = lvl
            shield.collectionBehavior = [.canJoinAllSpaces, .stationary, .fullScreenAuxiliary, .ignoresCycle]
            shield.isOpaque = true
            shield.backgroundColor = .black
            shield.hasShadow = false
            shield.isReleasedWhenClosed = false
            shield.orderFrontRegardless()
            externalShieldWindows.append(shield)
        }
    }

    private func closeExternalDisplayShields() {
        for w in externalShieldWindows {
            w.orderOut(nil)
            w.close()
        }
        externalShieldWindows.removeAll(keepingCapacity: false)
    }

    private func currentBuiltinRotationDeg() -> Int {
        OPDFaceCameraPillarbox.normalizeDeg(Int(CGDisplayRotation(opdResolveBuiltinDisplayID()).rounded()))
    }

    private func installScreenParamObserver() {
        removeScreenParamObserver()
        screenParamObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, self.isLocked, let win = self.window else { return }
                self.fitRotationBackdropWindow()
                self.fitWindowToBuiltinScreen(win)
                if !self.rotationTransitionActive &&
                   self.powerState.phase != .dragging &&
                   self.powerState.phase != .animatingOut &&
                   self.powerState.phase != .animatingBack {
                    self.rotationBackdropWindow?.order(.below, relativeTo: win.windowNumber)
                }
                self.refreshExternalDisplayShields()
                self.logMetric("curtain_rotated rot=\(self.currentBuiltinRotationDeg()) frame=\(Int(win.frame.width))x\(Int(win.frame.height))")
            }
        }
    }

    private func removeScreenParamObserver() {
        if let obs = screenParamObserver {
            NotificationCenter.default.removeObserver(obs)
            screenParamObserver = nil
        }
    }

    private func startClockTimerIfNeeded() {
        guard clockTimer == nil else { return }
        // 1s clock/cooldown refresh ONLY while curtain is lit (stopped completely on screenOff -> 0 wakeups!)
        clockTimer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in
            Task { @MainActor in
                guard let self, self.isLocked, !self.powerState.screenOff else { return }
                self.ui.now = Date()
                if self.ui.cooldownSec > 0 {
                    self.ui.cooldownSec -= 1
                    if self.ui.cooldownSec == 0 { self.ui.bannerMessage = "" }
                }
            }
        }
    }

    private func stopClockTimer() {
        clockTimer?.invalidate()
        clockTimer = nil
    }

    // Iron Rule #6: Block Cmd+Tab, Cmd+Space, Cmd+Q, Mission Control, Dock, Menu Bar while locked.
    private func installInputEscapeShield() {
        if !inputEscapeShieldInstalled {
            savedPresentationOptions = NSApp.presentationOptions
            inputEscapeShieldInstalled = true
        }
        NSApp.presentationOptions = [
            .disableProcessSwitching,
            .disableForceQuit,
            .disableHideApplication,
            .disableSessionTermination,
            .hideDock,
            .hideMenuBar,
        ]

        guard eventTap == nil else { return }
        let mask: CGEventMask = (1 << CGEventType.keyDown.rawValue)
        let callback: CGEventTapCallBack = { _, type, event, refcon in
            if type == .tapDisabledByTimeout || type == .tapDisabledByUserInput {
                if let refcon {
                    let ctrl = Unmanaged<OPDCurtainLockController>.fromOpaque(refcon).takeUnretainedValue()
                    if let tap = ctrl.eventTap {
                        CGEvent.tapEnable(tap: tap, enable: true)
                    }
                }
                return Unmanaged.passUnretained(event)
            }
            if type == .keyDown {
                let code = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
                let fl = event.flags
                var mods = OPDCurtainKeyModifiers()
                if fl.contains(.maskCommand)   { mods.insert(.command) }
                if fl.contains(.maskControl)   { mods.insert(.control) }
                if fl.contains(.maskAlternate) { mods.insert(.option) }
                if fl.contains(.maskShift)     { mods.insert(.shift) }
                if OPDCurtainShortcutFilter.shouldSwallow(keyCode: code, modifiers: mods) {
                    if OPDCurtainShortcutFilter.isBottomBezelUnlockKey(keyCode: code, modifiers: mods),
                       let refcon {
                        let ctrl = Unmanaged<OPDCurtainLockController>.fromOpaque(refcon).takeUnretainedValue()
                        Task { @MainActor in
                            ctrl.handleBottomBezelUnlockKeyIfEligible()
                        }
                    }
                    return nil // Swallow system shortcut cleanly
                }
            }
            return Unmanaged.passUnretained(event)
        }
        let selfPtr = Unmanaged.passUnretained(self).toOpaque()
        // Prefer .cghidEventTap so system-level hotkeys (Cmd+Opt+D Dock toggle, F3 Mission Control)
        // are intercepted before WindowServer/Dock; gracefully fall back to .cgSessionEventTap.
        let tap = CGEvent.tapCreate(
            tap: .cghidEventTap,
            place: .headInsertEventTap,
            options: .defaultTap,
            eventsOfInterest: mask,
            callback: callback,
            userInfo: selfPtr
        ) ?? CGEvent.tapCreate(
            tap: .cgSessionEventTap,
            place: .headInsertEventTap,
            options: .defaultTap,
            eventsOfInterest: mask,
            callback: callback,
            userInfo: selfPtr
        )
        if let tap {
            let src = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0)
            CFRunLoopAddSource(CFRunLoopGetMain(), src, .commonModes)
            CGEvent.tapEnable(tap: tap, enable: true)
            eventTap = tap
            eventTapSource = src
        }
    }

    private func removeInputEscapeShield() {
        if let tap = eventTap {
            CGEvent.tapEnable(tap: tap, enable: false)
            if let src = eventTapSource {
                CFRunLoopRemoveSource(CFRunLoopGetMain(), src, .commonModes)
            }
            CFMachPortInvalidate(tap)
            eventTap = nil
            eventTapSource = nil
        }
        if inputEscapeShieldInstalled {
            NSApp.presentationOptions = savedPresentationOptions
            inputEscapeShieldInstalled = false
        }
    }

    private func applyStatusSnapshot(_ resp: [String: Any]?) {
        guard let resp else { return }
        ui.username = (resp["username"] as? String) ?? NSUserName()
        ui.pinEnabled = (resp["pinEnabled"] as? Bool) ?? true
        ui.pinLength = (resp["pinLength"] as? Int) ?? 4
        ui.patternEnabled = (resp["patternEnabled"] as? Bool) ?? false
        ui.hidePattern = (resp["hidePattern"] as? Bool) ?? false
        ui.forceNative = (resp["forceNativePassword"] as? Bool) ?? false
        ui.cooldownSec = (resp["cooldownRemaining"] as? Int) ?? 0
        let defMode = (resp["defaultMode"] as? String) ?? "pin"
        ui.inputMode = ui.forceNative ? "native" : ((defMode == "pattern" && ui.patternEnabled) ? "pattern" : (ui.pinEnabled ? "pin" : "native"))
        faceEnrolled = (resp["faceEnrolled"] as? Bool) ?? false
        faceEnabled = (resp["faceEnabled"] as? Bool) ?? false
        faceRamArmed = (resp["faceRamArmed"] as? Bool) ?? false
        faceAssetsReady = (resp["faceAssetsReady"] as? Bool) ?? false
    }

    private func loadCurrentWallpaperImageAsync(forLockGen myLockGen: UInt64) {
        guard let scr = opdBuiltinNSScreen() ?? NSScreen.main,
              let url = NSWorkspace.shared.desktopImageURL(for: scr) else { return }
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let img = NSImage(contentsOf: url)
            Task { @MainActor [weak self] in
                guard let self, self.lockGeneration == myLockGen, self.isLocked else { return }
                self.canvas?.setWallpaperImage(img)
                self.rotationBackdropView?.setWallpaperCG(self.canvas?.sourceWallpaperCG)
            }
        }
    }

    private func logMetric(_ line: String) {
        let ts = String(format: "%.3f", CACurrentMediaTime())
        let full = "[\(ts)] [curtain] \(line)\n"
        fputs(full, stdout)
        fflush(stdout)
        // Write safely inside user-owned ~/Library/Logs with O_NOFOLLOW + 256 KB cap (never /tmp!).
        let logDir = NSHomeDirectory() + "/Library/Logs"
        try? FileManager.default.createDirectory(atPath: logDir, withIntermediateDirectories: true)
        let path = logDir + "/opd-curtain-metrics.log"
        let fd = Darwin.open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0o600)
        if fd >= 0 {
            var st = stat()
            if fstat(fd, &st) == 0 && st.st_size > 262_144 {
                _ = ftruncate(fd, 0)
            }
            _ = full.withCString { cstr in
                Darwin.write(fd, cstr, strlen(cstr))
            }
            Darwin.close(fd)
        }
    }
}
