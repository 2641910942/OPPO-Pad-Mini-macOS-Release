// SPDX-License-Identifier: BSD-2-Clause-Patent
// Automatically adapts the frontmost application's resizable standard window
// to fit the new visible screen frame after display rotation, and keeps
// overflowing secondary windows (AXSheet / AXDialog / oversized NSOpenPanel)
// usable in portrait mode by:
//   1. Two-phase fit: shrinking resizable panels first, reading back actual bounds,
//      then shifting the movable panel or attached sheet's parent window cleanly
//      without double-sided clipping.
//   2. Floating non-activating Liquid Glass Pan Pill when macOS enforces a hard
//      minimum width wider than the portrait screen (e.g. macOS 27 NSOpenPanel
//      `1059x266` on `840x1260` portrait), enabling 1-tap or 1-finger panning
//      between the left sidebar and right action buttons with automatic dismissal.
//
// Design:
//   - Captures a lock-free CGWindowList snapshot immediately before rotation so
//     WindowServer's temporary clamping does not erase the pre-rotation window size.
//   - Debounces NSApplication.didChangeScreenParametersNotification (~220 ms) so
//     SLSSetDisplayRotation + preserveHiDPIScale + Dock relayout settle first.
//   - In portrait / narrow orientations, attaches a lightweight event-driven AXObserver
//     to the active regular app with zero idle polling and ~150 ms animation settle.
//   - Runs all cross-process AXUIElement IPC off @MainActor on a serial queue with
//     short messaging timeouts; stays completely idle (0% CPU, 0 prompts) if untrusted.

import AppKit
@preconcurrency import ApplicationServices
import CoreGraphics
import Foundation
import QuartzCore
import SwiftUI

private struct OPDSecondaryWindowMatch: @unchecked Sendable {
    let secondary: AXUIElement
    let secondaryHash: UInt
    let kind: OPDSecondaryWindowKind
    let secondaryQuartz: CGRect
    let secSizeSettable: Bool
    let secPosSettable: Bool
    let parent: AXUIElement?
    let parentQuartz: CGRect?
    let parentSizeSettable: Bool
    let parentPosSettable: Bool
}

private struct OPDActivePanTarget: @unchecked Sendable {
    let pid: pid_t
    let appName: String
    let secondary: AXUIElement
    let secondaryHash: UInt
    let movable: AXUIElement
    let movableSize: CGSize
    let movableOriginAppKit: CGPoint
    let panState: OPDSecondaryPanState
    let primaryMaxY: CGFloat
}

private struct OPDSecondaryFitOutcome: @unchecked Sendable {
    let foundSecondary: Bool
    let secondaryHash: UInt
    let resizeRejectedHash: UInt?
    let panTarget: OPDActivePanTarget?
}

// MARK: - Non-Activating Floating Liquid Glass Pan Pill (Oversized Portrait Sheets / Panels)

private final class OPDSecondaryPanPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

@available(macOS 26.0, *)
private struct OPDSecondaryPanPillView: View {
    let progress: CGFloat
    let visibleFraction: CGFloat

    var body: some View {
        let canPanLeft = progress > 0.04
        let canPanRight = progress < 0.96
        let accent = Color(red: 0.08, green: 0.56, blue: 1.0)

        HStack(spacing: 0) {
            // Left quick-snap button: reveals left sidebar (sheet.minX = 0)
            HStack(spacing: 3) {
                Image(systemName: "chevron.left")
                    .font(.system(size: 11, weight: .bold))
                Text("侧栏")
                    .font(.system(size: 12, weight: .semibold))
            }
            .foregroundStyle(canPanLeft ? Color.white : Color.white.opacity(0.40))
            .frame(width: 74, height: 30)
            .background(
                Capsule()
                    .fill(canPanLeft ? accent.opacity(0.88) : Color.white.opacity(0.08))
            )
            .padding(.leading, 4)

            // Center drag grip + live viewport slice indicator
            VStack(spacing: 3) {
                Image(systemName: "line.3.horizontal")
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(Color.white.opacity(0.72))
                ZStack(alignment: .leading) {
                    Capsule()
                        .fill(Color.white.opacity(0.22))
                        .frame(width: 54, height: 4)
                    let thumbW = max(14.0, round(54.0 * visibleFraction))
                    let maxOffset = max(0.0, 54.0 - thumbW)
                    Capsule()
                        .fill(Color.white.opacity(0.92))
                        .frame(width: thumbW, height: 4)
                        .offset(x: round(maxOffset * progress))
                }
            }
            .frame(width: 74, height: 38)

            // Right quick-snap button: reveals Cancel / Open action buttons (sheet.maxX = 840)
            HStack(spacing: 3) {
                Text("按钮")
                    .font(.system(size: 12, weight: .semibold))
                Image(systemName: "chevron.right")
                    .font(.system(size: 11, weight: .bold))
            }
            .foregroundStyle(canPanRight ? Color.white : Color.white.opacity(0.40))
            .frame(width: 74, height: 30)
            .background(
                Capsule()
                    .fill(canPanRight ? accent.opacity(0.88) : Color.white.opacity(0.08))
            )

            // Compact dismiss button for the current sheet
            Image(systemName: "xmark")
                .font(.system(size: 10, weight: .bold))
                .foregroundStyle(Color.white.opacity(0.68))
                .frame(width: 26, height: 30)
                .padding(.trailing, 4)
        }
        .frame(width: 256, height: 38)
        .glassEffect(.clear.tint(Color.black.opacity(0.46)), in: .capsule)
        .padding(8)
        .environment(\.colorScheme, .dark)
    }
}

@available(macOS 26.0, *)
@MainActor
private final class OPDPanPillDirectTouchGR: NSGestureRecognizer {
    weak var touchView: OPDSecondaryPanTouchView?

    init(touchView: OPDSecondaryPanTouchView) {
        self.touchView = touchView
        super.init(target: nil, action: nil)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not used")
    }

    override func touchesBegan(with event: NSEvent) {
        guard let v = touchView, let t = event.touches(matching: .began, in: v).first else { return }
        v.handleDirectDown(localPt: t.location(in: v))
        if state == .possible { state = .began }
    }

    override func touchesMoved(with event: NSEvent) {
        guard let v = touchView, let t = event.touches(matching: .moved, in: v).first else { return }
        v.handleDirectMove(localPt: t.location(in: v))
        if state == .began || state == .changed { state = .changed }
    }

    override func touchesEnded(with event: NSEvent) {
        guard let v = touchView else { return }
        v.handleDirectUp(cancelled: false)
        state = .ended
    }

    override func touchesCancelled(with event: NSEvent) {
        guard let v = touchView else { return }
        v.handleDirectUp(cancelled: true)
        state = .cancelled
    }
}

@available(macOS 26.0, *)
@MainActor
private final class OPDSecondaryPanTouchView: NSView {
    var onSnapLeft: (() -> Void)?
    var onSnapRight: (() -> Void)?
    var onDismiss: (() -> Void)?
    var onDragDeltaX: ((CGFloat) -> Void)?

    private var downLocalPt: NSPoint = .zero
    private var downScreenPt: NSPoint = .zero
    private var lastScreenPt: NSPoint = .zero
    private var didDrag: Bool = false
    private var lastDirectTouchTime: CFTimeInterval = 0

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        allowedTouchTypes = [.direct]
        addGestureRecognizer(OPDPanPillDirectTouchGR(touchView: self))
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not used")
    }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    private func screenPt(forLocal pt: NSPoint) -> NSPoint {
        guard let win = window else { return NSEvent.mouseLocation }
        return win.convertPoint(toScreen: convert(pt, to: nil))
    }

    func handleDirectDown(localPt: NSPoint) {
        lastDirectTouchTime = CACurrentMediaTime()
        downLocalPt = localPt
        downScreenPt = screenPt(forLocal: localPt)
        lastScreenPt = downScreenPt
        didDrag = false
    }

    func handleDirectMove(localPt: NSPoint) {
        lastDirectTouchTime = CACurrentMediaTime()
        let cur = screenPt(forLocal: localPt)
        if abs(cur.x - downScreenPt.x) > 6.0 {
            didDrag = true
        }
        if didDrag {
            let dx = cur.x - lastScreenPt.x
            lastScreenPt = cur
            if abs(dx) >= 0.5 {
                onDragDeltaX?(dx)
            }
        }
    }

    func handleDirectUp(cancelled: Bool) {
        lastDirectTouchTime = CACurrentMediaTime()
        defer { didDrag = false }
        if cancelled || didDrag { return }
        dispatchTap(atLocalX: downLocalPt.x)
    }

    override func mouseDown(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        downLocalPt = convert(event.locationInWindow, from: nil)
        downScreenPt = NSEvent.mouseLocation
        lastScreenPt = downScreenPt
        didDrag = false
    }

    override func mouseDragged(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        let cur = NSEvent.mouseLocation
        if abs(cur.x - downScreenPt.x) > 6.0 {
            didDrag = true
        }
        if didDrag {
            let dx = cur.x - lastScreenPt.x
            lastScreenPt = cur
            if abs(dx) >= 0.5 {
                onDragDeltaX?(dx)
            }
        }
    }

    override func mouseUp(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        defer { didDrag = false }
        if didDrag { return }
        let upLocal = convert(event.locationInWindow, from: nil)
        dispatchTap(atLocalX: upLocal.x)
    }

    private func dispatchTap(atLocalX x: CGFloat) {
        // Capsule spans [8, 264] inside the 272 pt panel frame.
        let innerX = x - 8.0
        if innerX < 82.0 {
            onSnapLeft?()
        } else if innerX >= 152.0 && innerX < 228.0 {
            onSnapRight?()
        } else if innerX >= 228.0 {
            onDismiss?()
        }
    }
}

@available(macOS 26.0, *)
@MainActor
private final class OPDSecondaryPanHUDController {
    private let axQueue: DispatchQueue
    private let panel: OPDSecondaryPanPanel
    private let hosting: NSHostingView<OPDSecondaryPanPillView>
    private let touchOverlay: OPDSecondaryPanTouchView

    private var activeTarget: OPDActivePanTarget?
    private var livenessTimer: Timer?
    private var panInFlight: Bool = false
    private var pendingMovableOrigin: CGPoint?
    private var dismissedWindowHash: UInt = 0
    private var isVisible: Bool = false

    init(axQueue: DispatchQueue) {
        self.axQueue = axQueue
        let rect = NSRect(x: 0, y: 0, width: 272, height: 54)
        panel = OPDSecondaryPanPanel(
            contentRect: rect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isFloatingPanel = true
        panel.becomesKeyOnlyIfNeeded = true
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.appearance = NSAppearance(named: .darkAqua)
        panel.hasShadow = false
        panel.ignoresMouseEvents = false
        panel.level = NSWindow.Level(rawValue: NSWindow.Level.floating.rawValue + 2)
        panel.collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]

        let root = NSView(frame: rect)
        root.wantsLayer = true
        root.layer?.backgroundColor = NSColor.clear.cgColor

        hosting = NSHostingView(rootView: OPDSecondaryPanPillView(progress: 0.0, visibleFraction: 0.79))
        hosting.sizingOptions = []
        hosting.frame = rect
        hosting.autoresizingMask = [.width, .height]
        hosting.wantsLayer = true
        hosting.layer?.backgroundColor = NSColor.clear.cgColor
        root.addSubview(hosting)

        touchOverlay = OPDSecondaryPanTouchView(frame: rect)
        touchOverlay.autoresizingMask = [.width, .height]
        root.addSubview(touchOverlay)

        panel.contentView = root

        touchOverlay.onSnapLeft = { [weak self] in
            self?.snapToEdge(rightEdge: false)
        }
        touchOverlay.onSnapRight = { [weak self] in
            self?.snapToEdge(rightEdge: true)
        }
        touchOverlay.onDragDeltaX = { [weak self] dx in
            self?.applyInteractivePan(deltaX: dx)
        }
        touchOverlay.onDismiss = { [weak self] in
            guard let self else { return }
            if let t = self.activeTarget {
                self.dismissedWindowHash = t.secondaryHash
            }
            self.hide()
        }
    }

    func clearDismissalIfDifferent(secondaryHash: UInt) {
        if secondaryHash == 0 || secondaryHash != dismissedWindowHash {
            dismissedWindowHash = 0
        }
    }

    func showOrUpdate(target: OPDActivePanTarget) {
        if target.secondaryHash != 0 && target.secondaryHash == dismissedWindowHash {
            hide()
            return
        }
        let wasVisible = isVisible
        let prevHash = activeTarget?.secondaryHash ?? 0
        activeTarget = target
        hosting.rootView = OPDSecondaryPanPillView(
            progress: target.panState.progress,
            visibleFraction: target.panState.visibleFraction
        )
        let f = target.panState.hudFrame
        if abs(panel.frame.minX - f.minX) >= 1.0 || abs(panel.frame.minY - f.minY) >= 1.0
            || abs(panel.frame.width - f.width) >= 1.0 || abs(panel.frame.height - f.height) >= 1.0 {
            panel.setFrame(f, display: true, animate: false)
        }
        if !isVisible {
            panel.orderFrontRegardless()
            isVisible = true
            startLivenessTimer()
        }
        if !wasVisible || prevHash != target.secondaryHash {
            opdKbdPerfLog(String(
                format: "[win-adapt-pan] show app=%@ pid=%d sec=(%.0f,%.0f,%.0f,%.0f) hud=(%.0f,%.0f,%.0f,%.0f) progress=%.2f",
                target.appName, target.pid,
                target.panState.secondaryFrame.minX, target.panState.secondaryFrame.minY,
                target.panState.secondaryFrame.width, target.panState.secondaryFrame.height,
                f.minX, f.minY, f.width, f.height, target.panState.progress
            ))
        }
    }

    func hide() {
        stopLivenessTimer()
        pendingMovableOrigin = nil
        activeTarget = nil
        if isVisible {
            panel.orderOut(nil)
            isVisible = false
        }
    }

    private func snapToEdge(rightEdge: Bool) {
        guard let t = activeTarget else { return }
        let delta = rightEdge ? t.panState.minDeltaX : t.panState.maxDeltaX
        if abs(delta) < 1.0 { return }
        applyInteractivePan(deltaX: delta)
        opdKbdPerfLog(String(
            format: "[win-adapt-pan] snap=%@ app=%@ pid=%d deltaX=%.0f",
            rightEdge ? "right" : "left", t.appName, t.pid, delta
        ))
    }

    private func applyInteractivePan(deltaX: CGFloat) {
        guard let t = activeTarget else { return }
        let newMovableOrigin = opdComputePanTargetOrigin(
            currentMovableOrigin: t.movableOriginAppKit,
            currentSecondary: t.panState.secondaryFrame,
            requestedDeltaX: deltaX,
            visibleFrame: t.panState.visibleFrame
        )
        let appliedDx = newMovableOrigin.x - t.movableOriginAppKit.x
        guard abs(appliedDx) >= 1.0 else { return }

        let shiftedSec = CGRect(
            x: round(t.panState.secondaryFrame.minX + appliedDx),
            y: t.panState.secondaryFrame.minY,
            width: t.panState.secondaryFrame.width,
            height: t.panState.secondaryFrame.height
        )
        if let updatedPan = opdComputeSecondaryPanState(
            secondary: shiftedSec,
            visibleFrame: t.panState.visibleFrame
        ) {
            let updatedTarget = OPDActivePanTarget(
                pid: t.pid,
                appName: t.appName,
                secondary: t.secondary,
                secondaryHash: t.secondaryHash,
                movable: t.movable,
                movableSize: t.movableSize,
                movableOriginAppKit: newMovableOrigin,
                panState: updatedPan,
                primaryMaxY: t.primaryMaxY
            )
            activeTarget = updatedTarget
            hosting.rootView = OPDSecondaryPanPillView(
                progress: updatedPan.progress,
                visibleFraction: updatedPan.visibleFraction
            )
        }

        pendingMovableOrigin = newMovableOrigin
        if !panInFlight {
            flushPendingPan()
        }
    }

    private func flushPendingPan() {
        guard let t = activeTarget, let nextOrigin = pendingMovableOrigin else {
            panInFlight = false
            return
        }
        pendingMovableOrigin = nil
        panInFlight = true

        let pid = t.pid
        let movable = t.movable
        let secondary = t.secondary
        let movableSize = t.movableSize
        let primaryMaxY = t.primaryMaxY
        let targetAppKitRect = CGRect(origin: nextOrigin, size: movableSize)
        let targetQuartzOrigin = opdAppKitToQuartzRect(targetAppKitRect, primaryScreenMaxY: primaryMaxY).origin

        axQueue.async { [weak self] in
            let appElem = AXUIElementCreateApplication(pid)
            AXUIElementSetMessagingTimeout(appElem, 0.05)
            AXUIElementSetMessagingTimeout(movable, 0.05)
            let enhancedAttr = "AXEnhancedUserInterface" as CFString
            var hadEnhanced = false
            var enhRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElem, enhancedAttr, &enhRef) == .success,
               let n = enhRef as? NSNumber, n.boolValue {
                hadEnhanced = true
                AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanFalse)
            }
            var pt = targetQuartzOrigin
            if let axVal = AXValueCreate(.cgPoint, &pt) {
                AXUIElementSetAttributeValue(movable, kAXPositionAttribute as CFString, axVal)
            }
            if hadEnhanced {
                AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanTrue)
            }

            let actualSecQ = OPDRotationWindowAdapter.readRect(secondary)
            let actualMovQ = OPDRotationWindowAdapter.readRect(movable)
            Task { @MainActor [weak self] in
                guard let self else { return }
                if let cur = self.activeTarget, cur.secondaryHash == t.secondaryHash, self.pendingMovableOrigin == nil {
                    if let sq = actualSecQ, let mq = actualMovQ {
                        let secA = opdQuartzToAppKitRect(sq, primaryScreenMaxY: primaryMaxY)
                        let movA = opdQuartzToAppKitRect(mq, primaryScreenMaxY: primaryMaxY)
                        if let pan = opdComputeSecondaryPanState(secondary: secA, visibleFrame: cur.panState.visibleFrame) {
                            self.showOrUpdate(target: OPDActivePanTarget(
                                pid: cur.pid,
                                appName: cur.appName,
                                secondary: cur.secondary,
                                secondaryHash: cur.secondaryHash,
                                movable: cur.movable,
                                movableSize: movA.size,
                                movableOriginAppKit: movA.origin,
                                panState: pan,
                                primaryMaxY: primaryMaxY
                            ))
                        } else {
                            self.hide()
                        }
                    }
                }
                if self.pendingMovableOrigin != nil {
                    self.flushPendingPan()
                } else {
                    self.panInFlight = false
                }
            }
        }
    }

    /// Lightweight 0.5 s liveness check that runs ONLY while the Pan Pill is visible (0 timers when hidden).
    private func startLivenessTimer() {
        stopLivenessTimer()
        let timer = Timer(timeInterval: 0.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.checkLiveness()
            }
        }
        timer.tolerance = 0.2
        RunLoop.main.add(timer, forMode: .common)
        livenessTimer = timer
    }

    private func stopLivenessTimer() {
        livenessTimer?.invalidate()
        livenessTimer = nil
    }

    private func checkLiveness() {
        guard isVisible, !panInFlight, let t = activeTarget else { return }
        guard AXIsProcessTrusted(),
              let scr = opdBuiltinNSScreen(),
              let front = NSWorkspace.shared.frontmostApplication,
              front.processIdentifier == t.pid else {
            hide()
            return
        }
        let deg = opdNormalizeRotationDeg(Int(CGDisplayRotation(opdResolveBuiltinDisplayID()).rounded()))
        let vf = scr.visibleFrame
        let builtinFrame = scr.frame
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? scr.frame.maxY
        guard opdShouldMonitorSecondaryOverflow(rotationDeg: deg, visibleFrame: vf) else {
            hide()
            return
        }

        let secondary = t.secondary
        let movable = t.movable
        let hash = t.secondaryHash
        axQueue.async { [weak self] in
            let secQ = OPDRotationWindowAdapter.readRect(secondary)
            let movQ = OPDRotationWindowAdapter.readRect(movable)
            Task { @MainActor [weak self] in
                guard let self, let cur = self.activeTarget, cur.secondaryHash == hash else { return }
                guard let sq = secQ, let mq = movQ, sq.width >= 40, sq.height >= 40 else {
                    self.hide()
                    return
                }
                let secA = opdQuartzToAppKitRect(sq, primaryScreenMaxY: primaryMaxY)
                let movA = opdQuartzToAppKitRect(mq, primaryScreenMaxY: primaryMaxY)
                let onBuiltin = opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: secA, builtinScreenFrame: builtinFrame)
                    || opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: movA, builtinScreenFrame: builtinFrame)
                guard onBuiltin else {
                    self.hide()
                    return
                }
                if let pan = opdComputeSecondaryPanState(secondary: secA, visibleFrame: vf) {
                    self.showOrUpdate(target: OPDActivePanTarget(
                        pid: cur.pid,
                        appName: cur.appName,
                        secondary: cur.secondary,
                        secondaryHash: cur.secondaryHash,
                        movable: cur.movable,
                        movableSize: movA.size,
                        movableOriginAppKit: movA.origin,
                        panState: pan,
                        primaryMaxY: primaryMaxY
                    ))
                } else {
                    self.hide()
                }
            }
        }
    }
}

@available(macOS 26.0, *)
@MainActor
final class OPDRotationWindowAdapter {
    static let prefKeyEnabled = "AutoResizeWindowOnRotation"

    var isEnabled: Bool = true {
        didSet {
            UserDefaults.standard.set(isEnabled, forKey: Self.prefKeyEnabled)
            if isStarted {
                reconcileSecondaryObserver()
            }
        }
    }

    var localMainWindowProvider: (() -> NSWindow?)?

    private struct WindowSnapshot: Sendable {
        let name: String
        let frameAppKit: CGRect
    }

    private struct PreRotationSnapshot: Sendable {
        let timestamp: CFTimeInterval
        let deg: Int
        let visibleFrame: CGRect
        let frontPid: pid_t
        let windows: [WindowSnapshot]
    }

    private let axQueue = DispatchQueue(label: "org.unixnu.opdtouch.winadapt", qos: .userInteractive)
    private var panHUD: OPDSecondaryPanHUDController?
    private var screenObserver: NSObjectProtocol?
    private var appActivateObserver: NSObjectProtocol?
    private var debounceWork: DispatchWorkItem?
    private var secondaryDebounceWork: DispatchWorkItem?
    private var secondaryFollowupWork: DispatchWorkItem?
    private var secondaryObserver: AXObserver?
    private var observedSecondaryApp: AXUIElement?
    private var observedSecondaryPid: pid_t = 0
    private var secondaryResizeCooldown = OPDSecondaryResizeCooldown()
    private var isStarted: Bool = false

    private var lastSettledDeg: Int = 0
    private var lastSettledVisible: CGRect = .zero
    private var pendingOldDeg: Int?
    private var pendingOldVisible: CGRect?
    private var preSnapshot: PreRotationSnapshot?

    private static let ignoredBundleIDs: Set<String> = [
        "com.apple.loginwindow",
        "com.apple.dock",
        "com.apple.Spotlight",
        "com.apple.notificationcenterui",
        "com.apple.controlcenter",
        "com.apple.ScreenSaver.Engine",
        "com.apple.SecurityAgent",
        "com.apple.coreservices.uiagent",
        "com.apple.UserNotificationCenter",
        "com.apple.universalAccessAuthWarn",
    ]

    init() {
        let ud = UserDefaults.standard
        if ud.object(forKey: Self.prefKeyEnabled) != nil {
            isEnabled = ud.bool(forKey: Self.prefKeyEnabled)
        }
    }

    func start() {
        guard !isStarted else { return }
        isStarted = true
        refreshBaseline()

        screenObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.handleScreenParametersChanged()
            }
        }

        appActivateObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.reconcileSecondaryObserver()
            }
        }

        reconcileSecondaryObserver()
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        debounceWork?.cancel()
        debounceWork = nil
        secondaryDebounceWork?.cancel()
        secondaryDebounceWork = nil
        detachSecondaryObserver()
        if let obs = screenObserver {
            NotificationCenter.default.removeObserver(obs)
            screenObserver = nil
        }
        if let obs = appActivateObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
            appActivateObserver = nil
        }
    }

    /// Fast, non-blocking snapshot called right before SLSSetDisplayRotation runs.
    func capturePreRotationSnapshot() {
        guard isEnabled, Self.isSessionInteractive() else { return }
        let deg = Self.currentBuiltinRotationDeg()
        guard let scr = Self.builtinScreen() else { return }
        let vf = scr.visibleFrame
        let maxY = Self.quartzPrimaryMaxY()
        let frontPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
        var wins: [WindowSnapshot] = []
        if frontPid > 0 {
            wins = Self.snapshotWindowsForPid(frontPid, primaryScreenMaxY: maxY)
        }
        preSnapshot = PreRotationSnapshot(
            timestamp: CACurrentMediaTime(),
            deg: deg,
            visibleFrame: vf,
            frontPid: frontPid,
            windows: wins
        )
        if pendingOldDeg == nil {
            pendingOldDeg = deg
            pendingOldVisible = vf
        }
    }

    private func refreshBaseline() {
        lastSettledDeg = Self.currentBuiltinRotationDeg()
        lastSettledVisible = Self.builtinScreen()?.visibleFrame ?? .zero
    }

    private func handleScreenParametersChanged() {
        if pendingOldDeg == nil {
            pendingOldDeg = lastSettledDeg
            pendingOldVisible = lastSettledVisible
        }
        debounceWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                self?.onScreenParametersSettled()
            }
        }
        debounceWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.22, execute: work)
    }

    private func onScreenParametersSettled() {
        debounceWork = nil
        guard let scr = Self.builtinScreen() else {
            pendingOldDeg = nil
            pendingOldVisible = nil
            preSnapshot = nil
            return
        }
        let newDeg = Self.currentBuiltinRotationDeg()
        let newVisible = scr.visibleFrame
        let builtinFrame = scr.frame
        let primaryMaxY = Self.quartzPrimaryMaxY()

        let oldDeg = pendingOldDeg ?? lastSettledDeg
        let oldVisible = pendingOldVisible ?? lastSettledVisible
        let snap = preSnapshot

        pendingOldDeg = nil
        pendingOldVisible = nil
        preSnapshot = nil
        lastSettledDeg = newDeg
        lastSettledVisible = newVisible

        reconcileSecondaryObserver()

        guard isEnabled, Self.isSessionInteractive() else { return }
        guard opdShouldTriggerRotationAdapt(oldDeg: oldDeg, newDeg: newDeg, oldVisible: oldVisible, newVisible: newVisible) else {
            return
        }

        let effOldVisible: CGRect
        let validSnap: PreRotationSnapshot?
        if let snap, (CACurrentMediaTime() - snap.timestamp) < 2.5,
           snap.visibleFrame.width >= 200, snap.visibleFrame.height >= 200,
           opdNormalizeRotationDeg(snap.deg) == opdNormalizeRotationDeg(oldDeg) {
            effOldVisible = snap.visibleFrame
            validSnap = snap
        } else {
            effOldVisible = oldVisible
            validSnap = nil
        }

        adaptFrontmostWindow(
            oldDeg: oldDeg,
            newDeg: newDeg,
            oldVisible: effOldVisible,
            newVisible: newVisible,
            builtinFrame: builtinFrame,
            primaryMaxY: primaryMaxY,
            snapshot: validSnap
        )
    }

    private func adaptFrontmostWindow(
        oldDeg: Int,
        newDeg: Int,
        oldVisible: CGRect,
        newVisible: CGRect,
        builtinFrame: CGRect,
        primaryMaxY: CGFloat,
        snapshot: PreRotationSnapshot?
    ) {
        guard let front = NSWorkspace.shared.frontmostApplication else { return }
        let pid = front.processIdentifier
        let myPid = ProcessInfo.processInfo.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        let appName = front.localizedName ?? bundleID

        if Self.ignoredBundleIDs.contains(bundleID) { return }
        guard front.activationPolicy == .regular else { return }

        // Fast path for our own OPDTouchControl Control Center window (works even without AX trust).
        if pid == myPid {
            guard let win = localMainWindowProvider?(),
                  win.isVisible,
                  !win.isMiniaturized,
                  !win.styleMask.contains(.fullScreen),
                  win.styleMask.contains(.resizable) else {
                return
            }
            let baseFrame: CGRect
            if let snapshot, snapshot.frontPid == pid,
               let matched = Self.matchSnapshotFrame(title: win.title, snapshots: snapshot.windows) {
                baseFrame = matched
            } else {
                baseFrame = win.frame
            }
            guard opdShouldAdaptWindowOnBuiltinRotation(
                windowFrameAppKit: baseFrame,
                builtinScreenFrame: builtinFrame
            ) else { return }
            guard let target = opdComputeAdaptedWindowFrame(
                current: baseFrame,
                oldVisible: oldVisible,
                newVisible: newVisible
            ) else { return }
            win.setFrame(target, display: true, animate: false)
            if let clampedOrigin = opdClampOriginAfterResize(actual: win.frame, targetVisible: newVisible) {
                win.setFrameOrigin(clampedOrigin)
            }
            let actual = win.frame
            if let sheet = win.attachedSheet, sheet.isVisible {
                let secResizable = sheet.styleMask.contains(.resizable)
                // Two-phase local sheet fit: apply shrink first, then read back actual sheet.frame
                // before shifting the parent window so minSize-clamped sheets never mis-shift.
                if let targetSize = opdComputeSecondaryResizeTarget(
                    secondary: sheet.frame,
                    secondarySizeSettable: secResizable,
                    visibleFrame: newVisible
                ) {
                    let cur = sheet.frame
                    let targetRect = NSRect(
                        x: round(cur.midX - targetSize.width * 0.5),
                        y: round(cur.maxY - targetSize.height),
                        width: targetSize.width,
                        height: targetSize.height
                    )
                    sheet.setFrame(targetRect, display: true, animate: false)
                }
                if let posAdj = opdComputeSecondaryPositionFit(
                    actualSecondary: sheet.frame,
                    kind: .sheet,
                    secondaryPosSettable: false,
                    parent: win.frame,
                    parentSizeSettable: win.styleMask.contains(.resizable),
                    parentPosSettable: true,
                    visibleFrame: newVisible,
                    preferLeftAlignWhenDoubleClipped: true
                ), let targetParent = posAdj.targetParentFrame {
                    win.setFrame(targetParent, display: true, animate: false)
                }
            }
            opdKbdPerfLog(String(
                format: "[win-adapt] local app=%@ pid=%d rot=%d->%d base=(%.0f,%.0f,%.0f,%.0f) target=(%.0f,%.0f,%.0f,%.0f) actual=(%.0f,%.0f,%.0f,%.0f)",
                appName, pid, oldDeg, newDeg,
                baseFrame.minX, baseFrame.minY, baseFrame.width, baseFrame.height,
                target.minX, target.minY, target.width, target.height,
                actual.minX, actual.minY, actual.width, actual.height
            ))
            return
        }

        guard AXIsProcessTrusted() else { return }
        let snapWindows = (snapshot?.frontPid == pid) ? (snapshot?.windows ?? []) : []

        secondaryResizeCooldown.reset()
        axQueue.async { [weak self] in
            Self.adaptExternalWindowOffMain(
                pid: pid,
                appName: appName,
                oldDeg: oldDeg,
                newDeg: newDeg,
                oldVisible: oldVisible,
                newVisible: newVisible,
                builtinFrame: builtinFrame,
                primaryMaxY: primaryMaxY,
                snapWindows: snapWindows
            )
            if opdShouldMonitorSecondaryOverflow(rotationDeg: newDeg, visibleFrame: newVisible) {
                let outcome = Self.fitOverflowingSecondaryWindowOffMain(
                    pid: pid,
                    appName: appName,
                    visibleFrame: newVisible,
                    builtinFrame: builtinFrame,
                    primaryMaxY: primaryMaxY,
                    trigger: "rotation",
                    cooldownSnapshot: OPDSecondaryResizeCooldown(),
                    now: CACurrentMediaTime()
                )
                Task { @MainActor [weak self] in
                    self?.applySecondaryFitOutcome(outcome, pid: pid, trigger: "rotation", allowFollowup: false)
                }
            }
        }
    }

    // MARK: - Portrait Secondary Window (AXSheet / AXDialog / Oversized Panel) Overflow Guard

    private func reconcileSecondaryObserver() {
        guard isStarted, isEnabled, Self.isSessionInteractive(), AXIsProcessTrusted(),
              let scr = Self.builtinScreen() else {
            detachSecondaryObserver()
            return
        }
        let deg = Self.currentBuiltinRotationDeg()
        let vf = scr.visibleFrame
        guard opdShouldMonitorSecondaryOverflow(rotationDeg: deg, visibleFrame: vf) else {
            detachSecondaryObserver()
            return
        }
        guard let front = NSWorkspace.shared.frontmostApplication,
              front.activationPolicy == .regular else {
            detachSecondaryObserver()
            return
        }
        let pid = front.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        if pid <= 0 || pid == ProcessInfo.processInfo.processIdentifier || Self.ignoredBundleIDs.contains(bundleID) {
            detachSecondaryObserver()
            return
        }
        if observedSecondaryPid == pid && secondaryObserver != nil {
            return
        }
        attachSecondaryObserver(pid: pid)
        scheduleSecondaryWindowFit(trigger: "activate", allowFollowup: true)
    }

    private func attachSecondaryObserver(pid: pid_t) {
        detachSecondaryObserver()
        var obs: AXObserver?
        let refcon = Unmanaged.passUnretained(self).toOpaque()
        let err = AXObserverCreate(pid, { _, _, notif, refcon in
            guard let refcon else { return }
            let adapter = Unmanaged<OPDRotationWindowAdapter>.fromOpaque(refcon).takeUnretainedValue()
            let notifName = notif as String
            MainActor.assumeIsolated {
                let followup = notifName == (kAXSheetCreatedNotification as String)
                    || notifName == (kAXWindowCreatedNotification as String)
                    || notifName == (kAXFocusedWindowChangedNotification as String)
                    || notifName == (kAXMainWindowChangedNotification as String)
                adapter.scheduleSecondaryWindowFit(trigger: notifName, allowFollowup: followup)
            }
        }, &obs)
        guard err == .success, let obs else { return }

        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)
        AXObserverAddNotification(obs, appElem, kAXSheetCreatedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXWindowCreatedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXMainWindowChangedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXUIElementDestroyedNotification as CFString, refcon)
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)

        secondaryObserver = obs
        observedSecondaryApp = appElem
        observedSecondaryPid = pid
    }

    private func detachSecondaryObserver() {
        secondaryDebounceWork?.cancel()
        secondaryDebounceWork = nil
        secondaryFollowupWork?.cancel()
        secondaryFollowupWork = nil
        secondaryResizeCooldown.reset()
        panHUD?.hide()
        if let obs = secondaryObserver {
            if let appElem = observedSecondaryApp {
                AXObserverRemoveNotification(obs, appElem, kAXSheetCreatedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXWindowCreatedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXMainWindowChangedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXUIElementDestroyedNotification as CFString)
            }
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)
            secondaryObserver = nil
        }
        observedSecondaryApp = nil
        observedSecondaryPid = 0
    }

    private func scheduleSecondaryWindowFit(trigger: String, allowFollowup: Bool) {
        guard isStarted, isEnabled, Self.isSessionInteractive(), AXIsProcessTrusted() else { return }
        secondaryDebounceWork?.cancel()
        secondaryFollowupWork?.cancel()
        secondaryFollowupWork = nil
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                self?.runSecondaryWindowFit(trigger: trigger, allowFollowup: allowFollowup)
            }
        }
        secondaryDebounceWork = work
        // Wait ~150 ms for macOS sheet presentation animation to finish before measuring bounds.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15, execute: work)
    }

    private func runSecondaryWindowFit(trigger: String, allowFollowup: Bool) {
        secondaryDebounceWork = nil
        guard isStarted, isEnabled, Self.isSessionInteractive(), AXIsProcessTrusted(),
              let scr = Self.builtinScreen() else {
            panHUD?.hide()
            return
        }
        let deg = Self.currentBuiltinRotationDeg()
        let vf = scr.visibleFrame
        let builtinFrame = scr.frame
        let primaryMaxY = Self.quartzPrimaryMaxY()
        guard opdShouldMonitorSecondaryOverflow(rotationDeg: deg, visibleFrame: vf) else {
            panHUD?.hide()
            return
        }

        guard let front = NSWorkspace.shared.frontmostApplication,
              front.activationPolicy == .regular else {
            panHUD?.hide()
            return
        }
        let pid = front.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        let appName = front.localizedName ?? bundleID
        if pid <= 0 || pid == ProcessInfo.processInfo.processIdentifier || Self.ignoredBundleIDs.contains(bundleID) {
            panHUD?.hide()
            return
        }

        let now = CACurrentMediaTime()
        secondaryResizeCooldown.pruneExpired(now: now)
        let cooldownSnap = secondaryResizeCooldown

        axQueue.async { [weak self] in
            let outcome = Self.fitOverflowingSecondaryWindowOffMain(
                pid: pid,
                appName: appName,
                visibleFrame: vf,
                builtinFrame: builtinFrame,
                primaryMaxY: primaryMaxY,
                trigger: trigger,
                cooldownSnapshot: cooldownSnap,
                now: now
            )
            Task { @MainActor [weak self] in
                self?.applySecondaryFitOutcome(outcome, pid: pid, trigger: trigger, allowFollowup: allowFollowup)
            }
        }
    }

    private func applySecondaryFitOutcome(
        _ outcome: OPDSecondaryFitOutcome,
        pid: pid_t,
        trigger: String,
        allowFollowup: Bool
    ) {
        guard isStarted, isEnabled, observedSecondaryPid == pid else {
            panHUD?.hide()
            return
        }
        if let rejectedHash = outcome.resizeRejectedHash {
            secondaryResizeCooldown.recordRejected(windowKey: rejectedHash, now: CACurrentMediaTime())
        }
        panHUD?.clearDismissalIfDifferent(secondaryHash: outcome.secondaryHash)
        if let panTarget = outcome.panTarget {
            let hud = panHUD ?? {
                let created = OPDSecondaryPanHUDController(axQueue: axQueue)
                panHUD = created
                return created
            }()
            hud.showOrUpdate(target: panTarget)
        } else {
            panHUD?.hide()
            // Remote XPC open/save sheets (Powerbox) can finish layout slightly after initial
            // AXFocusedWindowChanged; perform one bounded follow-up check (~220 ms later).
            if allowFollowup && !outcome.foundSecondary {
                secondaryFollowupWork?.cancel()
                let work = DispatchWorkItem { [weak self] in
                    Task { @MainActor [weak self] in
                        self?.secondaryFollowupWork = nil
                        self?.runSecondaryWindowFit(trigger: "\(trigger)+settle", allowFollowup: false)
                    }
                }
                secondaryFollowupWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.22, execute: work)
            }
        }
    }

    private nonisolated static func fitOverflowingSecondaryWindowOffMain(
        pid: pid_t,
        appName: String,
        visibleFrame: CGRect,
        builtinFrame: CGRect,
        primaryMaxY: CGFloat,
        trigger: String,
        cooldownSnapshot: OPDSecondaryResizeCooldown,
        now: Double
    ) -> OPDSecondaryFitOutcome {
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)

        guard let target = findSecondaryWindow(
            in: appElem,
            visibleFrame: visibleFrame,
            builtinFrame: builtinFrame,
            primaryMaxY: primaryMaxY
        ) else {
            return OPDSecondaryFitOutcome(foundSecondary: false, secondaryHash: 0, resizeRejectedHash: nil, panTarget: nil)
        }
        let secBefore = opdQuartzToAppKitRect(target.secondaryQuartz, primaryScreenMaxY: primaryMaxY)
        var actualSec = secBefore
        var actualParent = target.parentQuartz.map { opdQuartzToAppKitRect($0, primaryScreenMaxY: primaryMaxY) }

        let enhancedAttr = "AXEnhancedUserInterface" as CFString
        var hadEnhanced = false
        var enhancedDisabled = false
        func disableEnhancedIfNeeded() {
            guard !enhancedDisabled else { return }
            enhancedDisabled = true
            var enhRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElem, enhancedAttr, &enhRef) == .success,
               let n = enhRef as? NSNumber, n.boolValue {
                hadEnhanced = true
                AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanFalse)
            }
        }
        defer {
            if hadEnhanced {
                AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanTrue)
            }
        }

        // Phase 1: Attempt shrinking resizable overflowing surfaces first, then ALWAYS read back
        // actual geometry before Phase 2 (macOS 27 NSOpenPanel enforces a 1059x266 minSize).
        // Skip futile repeat AXSize writes if this window already rejected shrink within cooldown.
        var attemptedResize = false
        var resizeRejectedHash: UInt? = nil
        if !cooldownSnapshot.shouldSkipResize(windowKey: target.secondaryHash, now: now),
           let targetSize = opdComputeSecondaryResizeTarget(
               secondary: actualSec,
               secondarySizeSettable: target.secSizeSettable,
               visibleFrame: visibleFrame
           ) {
            disableEnhancedIfNeeded()
            setSizeAttr(target.secondary, attr: kAXSizeAttribute, value: targetSize)
            attemptedResize = true
            if let qAfterResize = readRect(target.secondary) {
                actualSec = opdQuartzToAppKitRect(qAfterResize, primaryScreenMaxY: primaryMaxY)
            }
            if let pElem = target.parent, let pq = readRect(pElem) {
                actualParent = opdQuartzToAppKitRect(pq, primaryScreenMaxY: primaryMaxY)
            }
            if abs(actualSec.width - secBefore.width) < 2.0 && abs(actualSec.height - secBefore.height) < 2.0 {
                resizeRejectedHash = target.secondaryHash
            }
        }

        // Phase 2: Position fit based on ACTUAL post-resize frame (never optimistic prediction).
        let isFreshOpen = trigger == (kAXSheetCreatedNotification as String)
            || trigger == (kAXWindowCreatedNotification as String)
            || trigger == "rotation"
        var appliedPositionMove = false
        if let posAdj = opdComputeSecondaryPositionFit(
            actualSecondary: actualSec,
            kind: target.kind,
            secondaryPosSettable: target.secPosSettable,
            parent: actualParent,
            parentSizeSettable: target.parentSizeSettable,
            parentPosSettable: target.parentPosSettable,
            visibleFrame: visibleFrame,
            preferLeftAlignWhenDoubleClipped: isFreshOpen
        ) {
            disableEnhancedIfNeeded()
            if let targetSec = posAdj.targetSecondaryFrame, target.secPosSettable {
                let qSec = opdAppKitToQuartzRect(targetSec, primaryScreenMaxY: primaryMaxY)
                setPointAttr(target.secondary, attr: kAXPositionAttribute, value: qSec.origin)
                appliedPositionMove = true
            }
            if let targetParent = posAdj.targetParentFrame, let parentElem = target.parent {
                let qParent = opdAppKitToQuartzRect(targetParent, primaryScreenMaxY: primaryMaxY)
                if target.parentSizeSettable, let pAppKit = actualParent,
                   abs(targetParent.width - pAppKit.width) >= 2.0 || abs(targetParent.height - pAppKit.height) >= 2.0 {
                    setSizeAttr(parentElem, attr: kAXSizeAttribute, value: qParent.size)
                }
                if target.parentPosSettable {
                    setPointAttr(parentElem, attr: kAXPositionAttribute, value: qParent.origin)
                    appliedPositionMove = true
                }
            }
            if let qAfterMove = readRect(target.secondary) {
                actualSec = opdQuartzToAppKitRect(qAfterMove, primaryScreenMaxY: primaryMaxY)
            }
            if let pElem = target.parent, let pq = readRect(pElem) {
                actualParent = opdQuartzToAppKitRect(pq, primaryScreenMaxY: primaryMaxY)
            }
        }

        // Phase 3: If the window still exceeds portrait width after Phase 1 (unshrinkable panel such
        // as 1059 pt NSOpenPanel), prepare the floating Pan Pill target bound to the movable element.
        var panTarget: OPDActivePanTarget? = nil
        if let panState = opdComputeSecondaryPanState(secondary: actualSec, visibleFrame: visibleFrame) {
            if target.kind == .sheet, let pElem = target.parent, target.parentPosSettable, let pRect = actualParent {
                panTarget = OPDActivePanTarget(
                    pid: pid,
                    appName: appName,
                    secondary: target.secondary,
                    secondaryHash: target.secondaryHash,
                    movable: pElem,
                    movableSize: pRect.size,
                    movableOriginAppKit: pRect.origin,
                    panState: panState,
                    primaryMaxY: primaryMaxY
                )
            } else if target.secPosSettable {
                panTarget = OPDActivePanTarget(
                    pid: pid,
                    appName: appName,
                    secondary: target.secondary,
                    secondaryHash: target.secondaryHash,
                    movable: target.secondary,
                    movableSize: actualSec.size,
                    movableOriginAppKit: actualSec.origin,
                    panState: panState,
                    primaryMaxY: primaryMaxY
                )
            } else if let pElem = target.parent, target.parentPosSettable, let pRect = actualParent {
                panTarget = OPDActivePanTarget(
                    pid: pid,
                    appName: appName,
                    secondary: target.secondary,
                    secondaryHash: target.secondaryHash,
                    movable: pElem,
                    movableSize: pRect.size,
                    movableOriginAppKit: pRect.origin,
                    panState: panState,
                    primaryMaxY: primaryMaxY
                )
            }
        }

        if attemptedResize || appliedPositionMove || panTarget != nil {
            let kindStr: String
            switch target.kind {
            case .sheet: kindStr = "sheet"
            case .dialog: kindStr = "dialog"
            case .oversizedPanel: kindStr = "oversized"
            }
            opdKbdPerfLog(String(
                format: "[win-adapt-sheet] app=%@ pid=%d trigger=%@ kind=%@ before=(%.0f,%.0f,%.0f,%.0f) after=(%.0f,%.0f,%.0f,%.0f) pan=%d",
                appName, pid, trigger, kindStr,
                secBefore.minX, secBefore.minY, secBefore.width, secBefore.height,
                actualSec.minX, actualSec.minY, actualSec.width, actualSec.height,
                panTarget != nil ? 1 : 0
            ))
        }

        return OPDSecondaryFitOutcome(
            foundSecondary: true,
            secondaryHash: target.secondaryHash,
            resizeRejectedHash: resizeRejectedHash,
            panTarget: panTarget
        )
    }

    private nonisolated static func findSecondaryWindow(
        in appElem: AXUIElement,
        visibleFrame: CGRect,
        builtinFrame: CGRect,
        primaryMaxY: CGFloat
    ) -> OPDSecondaryWindowMatch? {
        var windows: [AXUIElement] = []
        var mainWin: AXUIElement? = nil
        for attr in [kAXFocusedWindowAttribute, kAXMainWindowAttribute] {
            var ref: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElem, attr as CFString, &ref) == .success,
               let r = ref, CFGetTypeID(r) == AXUIElementGetTypeID() {
                let el = r as! AXUIElement
                if attr == kAXMainWindowAttribute { mainWin = el }
                if !windows.contains(where: { CFEqual($0, el) }) {
                    windows.append(el)
                }
            }
        }
        var listRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, kAXWindowsAttribute as CFString, &listRef) == .success,
           let arr = listRef as? [AXUIElement] {
            for el in arr.prefix(12) {
                if !windows.contains(where: { CFEqual($0, el) }) {
                    windows.append(el)
                }
            }
        }

        let fallbackParent: AXUIElement? = {
            if let mw = mainWin {
                let role = copyStringAttr(mw, attr: kAXRoleAttribute) ?? ""
                let subrole = copyStringAttr(mw, attr: kAXSubroleAttribute) ?? ""
                if role == "AXWindow" && (subrole.isEmpty || subrole == "AXStandardWindow") {
                    return mw
                }
            }
            return windows.first { win in
                let role = copyStringAttr(win, attr: kAXRoleAttribute) ?? ""
                let subrole = copyStringAttr(win, attr: kAXSubroleAttribute) ?? ""
                return role == "AXWindow" && (subrole.isEmpty || subrole == "AXStandardWindow")
            }
        }()

        // 1. Check for attached sheets exposed under each window's AXSheets / AXChildren attributes
        //    (macOS AppKit / System Settings sheets commonly live at the end of AXChildren).
        for win in windows {
            AXUIElementSetMessagingTimeout(win, 0.05)
            if let sheet = findAttachedSheet(in: win), let secRect = readRect(sheet) {
                let secAppKit = opdQuartzToAppKitRect(secRect, primaryScreenMaxY: primaryMaxY)
                let parentOnBuiltin = readRect(win).map {
                    opdShouldAdaptWindowOnBuiltinRotation(
                        windowFrameAppKit: opdQuartzToAppKitRect($0, primaryScreenMaxY: primaryMaxY),
                        builtinScreenFrame: builtinFrame
                    )
                } ?? false
                let secOnBuiltin = opdShouldAdaptWindowOnBuiltinRotation(
                    windowFrameAppKit: secAppKit,
                    builtinScreenFrame: builtinFrame
                )
                guard secOnBuiltin || parentOnBuiltin else { continue }
                return buildSecondaryMatch(secondary: sheet, kind: .sheet, secRect: secRect, parent: win)
            }
        }

        // 2. Check top-level window list: prefer AXSheet / AXDialog first, then standalone oversized panels
        //    (such as TextEdit / Safari Cmd+O NSOpenPanel at 1059x448).
        var oversizedCandidate: (AXUIElement, CGRect)? = nil
        for win in windows {
            AXUIElementSetMessagingTimeout(win, 0.05)
            let role = copyStringAttr(win, attr: kAXRoleAttribute) ?? ""
            let subrole = copyStringAttr(win, attr: kAXSubroleAttribute) ?? ""
            let minimized = copyBoolAttr(win, attr: kAXMinimizedAttribute) ?? false
            let fullScreen = copyBoolAttr(win, attr: "AXFullScreen") ?? false
            guard let secRect = readRect(win) else { continue }
            let secAppKit = opdQuartzToAppKitRect(secRect, primaryScreenMaxY: primaryMaxY)
            guard let kind = opdClassifySecondaryWindow(
                role: role,
                subrole: subrole,
                isMinimized: minimized,
                isFullScreen: fullScreen,
                frame: secAppKit,
                visibleFrame: visibleFrame
            ) else { continue }

            let secOnBuiltin = opdShouldAdaptWindowOnBuiltinRotation(
                windowFrameAppKit: secAppKit,
                builtinScreenFrame: builtinFrame
            )

            if kind == .oversizedPanel {
                guard secOnBuiltin else { continue }
                if oversizedCandidate == nil {
                    oversizedCandidate = (win, secRect)
                }
                continue
            }

            var ownerWin: AXUIElement? = nil
            var parentRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(win, kAXParentAttribute as CFString, &parentRef) == .success,
               let pr = parentRef, CFGetTypeID(pr) == AXUIElementGetTypeID() {
                let pEl = pr as! AXUIElement
                let pRole = copyStringAttr(pEl, attr: kAXRoleAttribute) ?? ""
                if pRole == "AXWindow" && !CFEqual(pEl, win) {
                    ownerWin = pEl
                }
            }
            if ownerWin == nil, let fb = fallbackParent, !CFEqual(fb, win) {
                ownerWin = fb
            }
            let ownerOnBuiltin = ownerWin.flatMap { readRect($0) }.map {
                opdShouldAdaptWindowOnBuiltinRotation(
                    windowFrameAppKit: opdQuartzToAppKitRect($0, primaryScreenMaxY: primaryMaxY),
                    builtinScreenFrame: builtinFrame
                )
            } ?? false
            guard secOnBuiltin || ownerOnBuiltin else { continue }
            return buildSecondaryMatch(secondary: win, kind: kind, secRect: secRect, parent: ownerWin)
        }

        if let (panelWin, secRect) = oversizedCandidate {
            return buildSecondaryMatch(secondary: panelWin, kind: .oversizedPanel, secRect: secRect, parent: nil)
        }
        return nil
    }

    private nonisolated static func findAttachedSheet(in win: AXUIElement) -> AXUIElement? {
        for attr in ["AXSheets", kAXChildrenAttribute] {
            var ref: CFTypeRef?
            if AXUIElementCopyAttributeValue(win, attr as CFString, &ref) == .success,
               let arr = ref as? [AXUIElement], !arr.isEmpty {
                // AppKit appends attached AXSheet children to the tail of AXChildren; scan tail first,
                // then head up to 64 total elements so windows with toolbars/rulers never truncate it.
                let tailCount = min(arr.count, 32)
                for idx in stride(from: arr.count - 1, through: arr.count - tailCount, by: -1) {
                    let child = arr[idx]
                    AXUIElementSetMessagingTimeout(child, 0.04)
                    let role = copyStringAttr(child, attr: kAXRoleAttribute) ?? ""
                    let subrole = copyStringAttr(child, attr: kAXSubroleAttribute) ?? ""
                    if role == "AXSheet" || subrole == "AXSheet" {
                        return child
                    }
                }
                let headLimit = min(arr.count - tailCount, 32)
                if headLimit > 0 {
                    for idx in 0..<headLimit {
                        let child = arr[idx]
                        AXUIElementSetMessagingTimeout(child, 0.04)
                        let role = copyStringAttr(child, attr: kAXRoleAttribute) ?? ""
                        let subrole = copyStringAttr(child, attr: kAXSubroleAttribute) ?? ""
                        if role == "AXSheet" || subrole == "AXSheet" {
                            return child
                        }
                    }
                }
            }
        }
        return nil
    }

    private nonisolated static func buildSecondaryMatch(
        secondary: AXUIElement,
        kind: OPDSecondaryWindowKind,
        secRect: CGRect,
        parent: AXUIElement?
    ) -> OPDSecondaryWindowMatch {
        var secSz = DarwinBoolean(false)
        var secPos = DarwinBoolean(false)
        let secSizeSettable = (AXUIElementIsAttributeSettable(secondary, kAXSizeAttribute as CFString, &secSz) == .success) && secSz.boolValue
        let secPosSettable = (AXUIElementIsAttributeSettable(secondary, kAXPositionAttribute as CFString, &secPos) == .success) && secPos.boolValue

        var parentRect: CGRect? = nil
        var parentSizeSettable = false
        var parentPosSettable = false
        if let parent {
            AXUIElementSetMessagingTimeout(parent, 0.05)
            parentRect = readRect(parent)
            var pSz = DarwinBoolean(false)
            var pPos = DarwinBoolean(false)
            parentSizeSettable = (AXUIElementIsAttributeSettable(parent, kAXSizeAttribute as CFString, &pSz) == .success) && pSz.boolValue
            parentPosSettable = (AXUIElementIsAttributeSettable(parent, kAXPositionAttribute as CFString, &pPos) == .success) && pPos.boolValue
        }

        return OPDSecondaryWindowMatch(
            secondary: secondary,
            secondaryHash: UInt(CFHash(secondary)),
            kind: kind,
            secondaryQuartz: secRect,
            secSizeSettable: secSizeSettable,
            secPosSettable: secPosSettable,
            parent: parent,
            parentQuartz: parentRect,
            parentSizeSettable: parentSizeSettable,
            parentPosSettable: parentPosSettable
        )
    }

    private nonisolated static func adaptExternalWindowOffMain(
        pid: pid_t,
        appName: String,
        oldDeg: Int,
        newDeg: Int,
        oldVisible: CGRect,
        newVisible: CGRect,
        builtinFrame: CGRect,
        primaryMaxY: CGFloat,
        snapWindows: [WindowSnapshot]
    ) {
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)

        guard let (winElem, posSettable, title, liveQuartz) = findAdaptableWindow(in: appElem) else {
            return
        }

        let liveAppKit = opdQuartzToAppKitRect(liveQuartz, primaryScreenMaxY: primaryMaxY)
        let baseFrame: CGRect
        if let matched = matchSnapshotFrame(title: title, snapshots: snapWindows) {
            baseFrame = matched
        } else {
            baseFrame = liveAppKit
        }

        guard opdShouldAdaptWindowOnBuiltinRotation(
            windowFrameAppKit: baseFrame,
            builtinScreenFrame: builtinFrame
        ) else { return }

        guard let targetAppKit = opdComputeAdaptedWindowFrame(
            current: baseFrame,
            oldVisible: oldVisible,
            newVisible: newVisible
        ) else { return }

        // Skip if the live window is already at target (e.g. WindowServer already matched it).
        if abs(liveAppKit.minX - targetAppKit.minX) < 2.0
            && abs(liveAppKit.minY - targetAppKit.minY) < 2.0
            && abs(liveAppKit.width - targetAppKit.width) < 2.0
            && abs(liveAppKit.height - targetAppKit.height) < 2.0 {
            return
        }

        // Temporarily disable AXEnhancedUserInterface only if already enabled (prevents Electron/Chrome
        // from animating or dropping programmatic AXPosition/AXSize updates).
        let enhancedAttr = "AXEnhancedUserInterface" as CFString
        var hadEnhanced = false
        var enhRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, enhancedAttr, &enhRef) == .success,
           let n = enhRef as? NSNumber, n.boolValue {
            hadEnhanced = true
            AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanFalse)
        }
        defer {
            if hadEnhanced {
                AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanTrue)
            }
        }

        let targetQuartz = opdAppKitToQuartzRect(targetAppKit, primaryScreenMaxY: primaryMaxY)
        if posSettable {
            setPointAttr(winElem, attr: kAXPositionAttribute, value: targetQuartz.origin)
        }
        setSizeAttr(winElem, attr: kAXSizeAttribute, value: targetQuartz.size)

        // Read back actual frame and clamp origin if the app's minSize forced overflow.
        var actualQuartz = readRect(winElem) ?? targetQuartz
        var actualAppKit = opdQuartzToAppKitRect(actualQuartz, primaryScreenMaxY: primaryMaxY)
        if posSettable, let clampedOrigin = opdClampOriginAfterResize(actual: actualAppKit, targetVisible: newVisible) {
            let clampedAppKit = CGRect(origin: clampedOrigin, size: actualAppKit.size)
            let clampedQuartz = opdAppKitToQuartzRect(clampedAppKit, primaryScreenMaxY: primaryMaxY)
            setPointAttr(winElem, attr: kAXPositionAttribute, value: clampedQuartz.origin)
            actualQuartz = readRect(winElem) ?? clampedQuartz
            actualAppKit = opdQuartzToAppKitRect(actualQuartz, primaryScreenMaxY: primaryMaxY)
        }

        opdKbdPerfLog(String(
            format: "[win-adapt] app=%@ pid=%d rot=%d->%d base=(%.0f,%.0f,%.0f,%.0f) target=(%.0f,%.0f,%.0f,%.0f) actual=(%.0f,%.0f,%.0f,%.0f)",
            appName, pid, oldDeg, newDeg,
            baseFrame.minX, baseFrame.minY, baseFrame.width, baseFrame.height,
            targetAppKit.minX, targetAppKit.minY, targetAppKit.width, targetAppKit.height,
            actualAppKit.minX, actualAppKit.minY, actualAppKit.width, actualAppKit.height
        ))
    }

    private nonisolated static func findAdaptableWindow(in appElem: AXUIElement) -> (AXUIElement, Bool, String, CGRect)? {
        var candidates: [AXUIElement] = []
        for attr in [kAXFocusedWindowAttribute, kAXMainWindowAttribute] {
            var ref: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElem, attr as CFString, &ref) == .success,
               let r = ref, CFGetTypeID(r) == AXUIElementGetTypeID() {
                let el = r as! AXUIElement
                if !candidates.contains(where: { CFEqual($0, el) }) {
                    candidates.append(el)
                }
            }
        }
        var listRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, kAXWindowsAttribute as CFString, &listRef) == .success,
           let arr = listRef as? [AXUIElement] {
            for el in arr.prefix(8) {
                if !candidates.contains(where: { CFEqual($0, el) }) {
                    candidates.append(el)
                }
            }
        }

        for win in candidates {
            AXUIElementSetMessagingTimeout(win, 0.05)
            let role = copyStringAttr(win, attr: kAXRoleAttribute) ?? ""
            let subrole = copyStringAttr(win, attr: kAXSubroleAttribute) ?? ""
            let minimized = copyBoolAttr(win, attr: kAXMinimizedAttribute) ?? false
            let fullScreen = copyBoolAttr(win, attr: "AXFullScreen") ?? false
            var szSet = DarwinBoolean(false)
            let szSettable = (AXUIElementIsAttributeSettable(win, kAXSizeAttribute as CFString, &szSet) == .success) && szSet.boolValue
            guard opdIsAdaptableWindow(
                role: role,
                subrole: subrole,
                isMinimized: minimized,
                isFullScreen: fullScreen,
                isSizeSettable: szSettable
            ) else { continue }
            guard let rect = readRect(win) else { continue }
            var posSet = DarwinBoolean(false)
            let posSettable = (AXUIElementIsAttributeSettable(win, kAXPositionAttribute as CFString, &posSet) == .success) && posSet.boolValue
            let title = copyStringAttr(win, attr: kAXTitleAttribute) ?? ""
            return (win, posSettable, title, rect)
        }
        return nil
    }

    private nonisolated static func matchSnapshotFrame(title: String, snapshots: [WindowSnapshot]) -> CGRect? {
        guard !snapshots.isEmpty else { return nil }
        if !title.isEmpty, let exact = snapshots.first(where: { $0.name == title }) {
            return exact.frameAppKit
        }
        // Fallback to the largest standard-layer window (skips tiny browser bubbles like "Restore pages?").
        return snapshots.max(by: { ($0.frameAppKit.width * $0.frameAppKit.height) < ($1.frameAppKit.width * $1.frameAppKit.height) })?.frameAppKit
    }

    private static func snapshotWindowsForPid(_ pid: pid_t, primaryScreenMaxY: CGFloat) -> [WindowSnapshot] {
        guard let info = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else {
            return []
        }
        var out: [WindowSnapshot] = []
        for entry in info {
            guard let owner = entry[kCGWindowOwnerPID as String] as? NSNumber,
                  owner.int32Value == pid else { continue }
            let layer = (entry[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0
            guard layer == 0 else { continue }
            guard let boundsDict = entry[kCGWindowBounds as String] as? NSDictionary,
                  let qRect = CGRect(dictionaryRepresentation: boundsDict),
                  qRect.width >= 100, qRect.height >= 80 else { continue }
            let name = (entry[kCGWindowName as String] as? String) ?? ""
            out.append(WindowSnapshot(name: name, frameAppKit: opdQuartzToAppKitRect(qRect, primaryScreenMaxY: primaryScreenMaxY)))
        }
        return out
    }

    private static func quartzPrimaryMaxY() -> CGFloat {
        (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
    }

    private static func builtinScreen() -> NSScreen? {
        opdBuiltinNSScreen()
    }

    private static func currentBuiltinRotationDeg() -> Int {
        opdNormalizeRotationDeg(Int(CGDisplayRotation(opdResolveBuiltinDisplayID()).rounded()))
    }

    private static func isSessionInteractive() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else { return true }
        if let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool, !onConsole { return false }
        if let locked = dict["CGSSessionScreenIsLocked"] as? Bool, locked { return false }
        return true
    }

    private nonisolated static func copyStringAttr(_ el: AXUIElement, attr: String) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        return ref as? String
    }

    private nonisolated static func copyBoolAttr(_ el: AXUIElement, attr: String) -> Bool? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        return (ref as? NSNumber)?.boolValue
    }

    fileprivate nonisolated static func readRect(_ el: AXUIElement) -> CGRect? {
        var posRef: CFTypeRef?
        var sizeRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, kAXPositionAttribute as CFString, &posRef) == .success,
              AXUIElementCopyAttributeValue(el, kAXSizeAttribute as CFString, &sizeRef) == .success,
              let pr = posRef, let sr = sizeRef,
              CFGetTypeID(pr) == AXValueGetTypeID(), CFGetTypeID(sr) == AXValueGetTypeID() else {
            return nil
        }
        var pt = CGPoint.zero
        var sz = CGSize.zero
        guard AXValueGetValue(pr as! AXValue, .cgPoint, &pt),
              AXValueGetValue(sr as! AXValue, .cgSize, &sz) else {
            return nil
        }
        return CGRect(origin: pt, size: sz)
    }

    private nonisolated static func setPointAttr(_ el: AXUIElement, attr: String, value: CGPoint) {
        var pt = value
        if let axVal = AXValueCreate(.cgPoint, &pt) {
            AXUIElementSetAttributeValue(el, attr as CFString, axVal)
        }
    }

    private nonisolated static func setSizeAttr(_ el: AXUIElement, attr: String, value: CGSize) {
        var sz = value
        if let axVal = AXValueCreate(.cgSize, &sz) {
            AXUIElementSetAttributeValue(el, attr as CFString, axVal)
        }
    }
}
