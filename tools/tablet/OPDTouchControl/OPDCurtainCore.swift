// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDCurtainCore.swift — Zero-UI-dependency physics, power-state, and shortcut-filter core
// for Plan B Hybrid Dual-Track 120Hz iPadOS Curtain Lock + 6 Mobile Sleep/Battery Iron Rules.
//
// Compiled identically into OPDTouchControl.app and tests/curtain_host_test.swift (Gate C).

import Foundation

// MARK: - Curtain Lifecycle Phase

public enum OPDCurtainPhase: String, Equatable {
    case hidden
    case lockedCoverSheet   // Pure iOS Cover Sheet (clock + padlock + Home Indicator; no PIN clutter)
    case faceVerified       // Padlock unlocked green, waiting for 120Hz upward swipe
    case pinDrawer          // PIN / Pattern / Native password drawer revealed on demand / escalation
    case dragging           // Finger actively dragging curtain upward at 120Hz GPU transform
    case animatingOut       // Spring flying off top edge at 120Hz -> 0ms desktop reveal
    case animatingBack      // Spring bouncing back to y=0 -> restores opaque=true & 0fps
}

// MARK: - 120Hz Swipe-Up Physics & Analytical Spring

public struct OPDCurtainVelocitySample: Equatable {
    public let timeSec: Double
    public let y: Double

    public init(timeSec: Double, y: Double) {
        self.timeSec = timeSec
        self.y = y
    }
}

public struct OPDCurtainVelocityTracker {
    private var samples: [OPDCurtainVelocitySample] = []
    public let windowSec: Double

    public init(windowSec: Double = 0.055) {
        self.windowSec = windowSec
    }

    public mutating func reset() {
        samples.removeAll(keepingCapacity: true)
    }

    public mutating func addSample(timeSec: Double, y: Double) {
        samples.append(OPDCurtainVelocitySample(timeSec: timeSec, y: y))
        // Retain samples within trailing 40–60ms window (keep at least 2 most recent)
        let cutoff = timeSec - windowSec
        while samples.count > 2 && samples[0].timeSec < cutoff {
            samples.removeFirst()
        }
        if samples.count > 24 {
            samples.removeFirst(samples.count - 24)
        }
    }

    /// Instantaneous vertical velocity in pt/s (negative = upward swipe).
    public func velocityPtPerSec() -> Double {
        guard samples.count >= 2,
              let first = samples.first,
              let last = samples.last else { return 0.0 }
        let dt = last.timeSec - first.timeSec
        guard dt > 0.002 else { return 0.0 }
        return (last.y - first.y) / dt
    }
}

public enum OPDCurtainPhysics {
    /// Clamp raw drag translation: upward (negative) unconstrained up to -screenHeight,
    /// downward (positive) rubber-banded gently so the curtain never detaches from top edge.
    public static func rubberBandY(_ rawDy: Double, screenHeight: Double) -> Double {
        let h = max(320.0, screenHeight)
        if rawDy <= 0.0 {
            return max(-h * 1.05, rawDy)
        }
        // Subtle iOS rubber-band resistance for accidental downward pull
        return min(36.0, rawDy * 0.14)
    }

    /// Normalized dismiss progress in [0, 1] as curtain rises toward top edge.
    public static func dismissProgress(translationY: Double, screenHeight: Double) -> Double {
        let h = max(320.0, screenHeight)
        let up = max(0.0, -translationY)
        return min(1.0, up / (h * 0.65))
    }

    /// Live desktop scrim alpha smoothly fades as curtain rises (0.40 -> 0.0).
    public static func scrimOpacity(progress: Double) -> Double {
        let p = min(1.0, max(0.0, progress))
        return 0.40 * (1.0 - p)
    }

    /// Live backdrop blur overlay opacity smoothly dissolves (1.0 -> 0.0).
    public static func blurOverlayOpacity(progress: Double) -> Double {
        let p = min(1.0, max(0.0, progress))
        // Slight ease-out so live desktop emerges naturally from frame 1
        return max(0.0, 1.0 - pow(p, 0.85))
    }

    /// Decide on finger release whether to fly off top to desktop or bounce back to y=0.
    /// Both translationY and velocityY are negative for upward swipe.
    public static func shouldCommitDismiss(translationY: Double,
                                           velocityY: Double,
                                           screenHeight: Double) -> Bool {
        let h = max(320.0, screenHeight)
        let upDist = -translationY
        let upVel = -velocityY
        if upDist >= h * 0.18 { return true }
        if upVel >= 480.0 && upDist >= 18.0 { return true }
        // Projected landing distance after 140ms inertia
        if (upDist + upVel * 0.14) >= h * 0.25 && upDist >= 14.0 { return true }
        return false
    }

    /// Advance critically-damped analytical spring one step `dt` (clamped for stability).
    /// Returns updated (position, velocity, settled).
    public static func stepSpring(position: Double,
                                  velocity: Double,
                                  target: Double,
                                  stiffness: Double = 360.0,
                                  damping: Double = 38.0,
                                  dt: Double,
                                  posEpsilon: Double = 1.0,
                                  velEpsilon: Double = 18.0) -> (Double, Double, Bool) {
        let clampedDt = min(max(dt, 0.001), 0.033)
        // Semi-implicit Euler sub-stepped twice for crisp 120Hz accuracy & zero overshoot
        var x = position
        var v = velocity
        let subDt = clampedDt * 0.5
        for _ in 0..<2 {
            let force = -stiffness * (x - target) - damping * v
            v += force * subDt
            x += v * subDt
        }
        let settled = abs(x - target) <= posEpsilon && abs(v) <= velEpsilon
        if settled {
            return (target, 0.0, true)
        }
        return (x, v, false)
    }
}

public struct OPDCurtainRect: Equatable {
    public let x: Double
    public let y: Double
    public let width: Double
    public let height: Double

    public var minX: Double { x }
    public var maxX: Double { x + width }
    public var minY: Double { y }
    public var maxY: Double { y + height }
}

/// Computes an oversized square opaque backdrop rect centered on the built-in display so that
/// during 90/180/270-degree display rotation (before didChangeScreenParametersNotification fires),
/// WindowServer NEVER exposes underlying desktop pixels regardless of top-left or bottom-left anchoring.
public enum OPDCurtainRotationShield {
    public static func backdropRect(originX: Double, originY: Double, width: Double, height: Double) -> OPDCurtainRect {
        let m = max(320.0, max(width, height))
        let pad = m * 0.5
        return OPDCurtainRect(
            x: originX - pad,
            y: originY - pad,
            width: m + pad * 2.0,
            height: m + pad * 2.0
        )
    }
}

// MARK: - 120Hz Hardware Direct-Touch Swipe State Machine (Zero AppKit / SwiftUI Dependency)

public struct OPDCurtainTouchSample: Equatable {
    public let contactID: UInt8
    public let normX: Double // [0, 1] top-left origin, rotation-aware
    public let normY: Double // [0, 1] top-left origin (0 = top, 1 = bottom)

    public init(contactID: UInt8, normX: Double, normY: Double) {
        self.contactID = contactID
        self.normX = normX
        self.normY = normY
    }
}

public enum OPDCurtainTouchAction: Equatable {
    case none
    case ping
    case dragBegan(dy: Double, timeSec: Double)
    case dragMoved(dy: Double, timeSec: Double)
    case dragEnded(dy: Double, timeSec: Double, cancelled: Bool)
    case bottomBezelSwipeUpCommit(dy: Double, timeSec: Double)
    case revealPinDrawer
}

/// Deterministic 120Hz hardware touch classifier fed directly from OPDTouchBridge (IOKit HID
/// 0x27c6:0x9966). Bypasses AppKit NSHostingView direct-touch routing issues so 1-finger upward
/// swipe works across 100% of the screen while keeping taps/PIN digits/Pattern grid untouched.
public struct OPDCurtainTouchTracker {
    private enum TrackMode { case none, swipeUnlock, swipePin }

    private var activeID: UInt8? = nil
    private var mode: TrackMode = .none
    private var waitForAllLift: Bool = false
    private var startXPt: Double = 0
    private var startYPt: Double = 0
    private var startNormY: Double = 0
    private var lastDxPt: Double = 0
    private var lastDyPt: Double = 0
    private var minDyPt: Double = 0
    private var startTimeSec: Double = 0

    public private(set) var isFingerDown: Bool = false
    public private(set) var isSwipeEngaged: Bool = false
    public private(set) var lastSwipeEndTimeSec: Double = -10.0
    public private(set) var lastBottomEdgeSwipeUpTimeSec: Double = -10.0

    public init() {}

    public mutating func reset() {
        activeID = nil
        mode = .none
        waitForAllLift = false
        startXPt = 0
        startYPt = 0
        startNormY = 0
        lastDxPt = 0
        lastDyPt = 0
        minDyPt = 0
        startTimeSec = 0
        isFingerDown = false
        isSwipeEngaged = false
    }

    public mutating func processFrame(
        contacts: [OPDCurtainTouchSample],
        cancelled: Bool,
        screenWidth: Double,
        screenHeight: Double,
        timeSec: Double,
        canSwipeUnlock: Bool,
        canSwipeUpToPin: Bool
    ) -> OPDCurtainTouchAction {
        let w = max(320.0, screenWidth)
        let h = max(320.0, screenHeight)

        // Complete lift or kernel-cancelled frame: ALWAYS clear active contact so tracker can NEVER stall!
        if contacts.isEmpty || cancelled {
            let wasMode = mode
            let wasSwipeUnlock = (mode == .swipeUnlock && isSwipeEngaged)
            let finalDx = lastDxPt
            let finalDy = lastDyPt
            let bestUpDy = minDyPt
            let wasStartNormY = startNormY
            let dt = timeSec - startTimeSec
            // Detect kernel bottom-bezel Home-Bar cutoff (Opd2515TouchGesture bottomEdgePx=48px / cornerBand=88px):
            // 1-finger touch started in bottom 6.5% bezel, moved upward-dominantly (>= 8pt), and was abruptly
            // cancelled/cut off by kernel directEdgeZone==1 within 350ms.
            let isBottomBezelUpwardCutoff = cancelled &&
                contacts.count <= 1 &&
                wasStartNormY >= 0.935 &&
                bestUpDy <= -8.0 &&
                abs(bestUpDy) >= abs(finalDx) * 0.80 &&
                dt >= 0.0 && dt < 0.35
            if wasStartNormY >= 0.935 && bestUpDy <= -4.0 && dt >= 0.0 && dt < 0.45 && (wasMode == .swipeUnlock || canSwipeUnlock) {
                lastBottomEdgeSwipeUpTimeSec = timeSec
            }
            if wasSwipeUnlock || isBottomBezelUpwardCutoff {
                lastSwipeEndTimeSec = timeSec
            }
            activeID = nil
            mode = .none
            isFingerDown = false
            isSwipeEngaged = false
            waitForAllLift = !contacts.isEmpty
            startNormY = 0
            lastDxPt = 0
            lastDyPt = 0
            minDyPt = 0
            if isBottomBezelUpwardCutoff {
                if wasMode == .swipeUnlock || canSwipeUnlock {
                    return .bottomBezelSwipeUpCommit(dy: bestUpDy, timeSec: timeSec)
                }
                if wasMode == .swipePin || canSwipeUpToPin {
                    return .revealPinDrawer
                }
            }
            if wasSwipeUnlock {
                return .dragEnded(dy: finalDy,
                                  timeSec: timeSec,
                                  cancelled: cancelled)
            }
            return .none
        }

        // Multi-finger (2+): cancel any active 1-finger curtain drag and wait until all fingers lift.
        if contacts.count >= 2 {
            let wasSwipeUnlock = (mode == .swipeUnlock && isSwipeEngaged)
            let finalDy = lastDyPt
            if wasSwipeUnlock {
                lastSwipeEndTimeSec = timeSec
            }
            activeID = nil
            mode = .none
            isFingerDown = true
            isSwipeEngaged = false
            waitForAllLift = true
            lastDyPt = 0
            minDyPt = 0
            if wasSwipeUnlock {
                return .dragEnded(dy: finalDy, timeSec: timeSec, cancelled: true)
            }
            return .none
        }

        // Still waiting for all fingers to lift after a prior multi-finger or cancelled sequence.
        if waitForAllLift {
            isFingerDown = true
            return .none
        }

        let c = contacts[0]
        let xPt = c.normX * w
        let yPt = c.normY * h
        isFingerDown = true

        // Fresh 1-finger touchdown (or contact ID changed without an intervening 0-contact frame)
        if activeID == nil || activeID != c.contactID {
            if activeID != nil && mode == .swipeUnlock && isSwipeEngaged {
                // Active finger swapped IDs mid-drag without a 0-contact frame: end & bounce back cleanly
                // so the controller can NEVER remain stuck in `.dragging`!
                let finalDy = lastDyPt
                lastSwipeEndTimeSec = timeSec
                activeID = nil
                mode = .none
                isSwipeEngaged = false
                waitForAllLift = true
                lastDxPt = 0
                lastDyPt = 0
                minDyPt = 0
                return .dragEnded(dy: finalDy, timeSec: timeSec, cancelled: true)
            }
            activeID = c.contactID
            startXPt = xPt
            startYPt = yPt
            startNormY = c.normY
            lastDxPt = 0
            lastDyPt = 0
            minDyPt = 0
            startTimeSec = timeSec
            isSwipeEngaged = false
            if canSwipeUnlock {
                mode = .swipeUnlock
            } else if canSwipeUpToPin {
                mode = .swipePin
            } else {
                mode = .none
            }
            return .ping
        }

        // Ongoing 1-finger motion
        let dx = xPt - startXPt
        let dy = yPt - startYPt // top-down logical space: upward swipe => negative dy!
        lastDxPt = dx
        lastDyPt = dy
        if dy < minDyPt { minDyPt = dy }

        // If face verified mid-touch before swipePin engaged, upgrade seamlessly to swipeUnlock!
        if mode == .swipePin && !isSwipeEngaged && canSwipeUnlock {
            mode = .swipeUnlock
        }

        switch mode {
        case .swipeUnlock:
            if !isSwipeEngaged {
                // Engage 120Hz 1:1 drag once finger clearly moves upward (>= 8pt and vertical-dominant)
                if dy <= -8.0 && abs(dy) >= abs(dx) * 0.80 {
                    isSwipeEngaged = true
                    return .dragBegan(dy: dy, timeSec: timeSec)
                }
                return .none
            }
            return .dragMoved(dy: dy, timeSec: timeSec)

        case .swipePin:
            if !isSwipeEngaged && dy <= -48.0 && abs(dy) >= abs(dx) * 1.10 {
                isSwipeEngaged = true
                lastSwipeEndTimeSec = timeSec
                mode = .none
                return .revealPinDrawer
            }
            return .none

        case .none:
            // If face verified mid-touch (e.g. finger was resting as face unlocked), upgrade cleanly
            // ONLY if finger starts a fresh upward motion from current anchor.
            if canSwipeUnlock {
                startXPt = xPt
                startYPt = yPt
                lastDyPt = 0
                minDyPt = 0
                mode = .swipeUnlock
            }
            return .none
        }
    }

    /// True if AppKit mouse/directTouch events should be suppressed so lifting a completed swipe
    /// does not accidentally click an underlying SwiftUI button or trigger onTapGesture.
    public func shouldSuppressAppKitClick(at timeSec: Double) -> Bool {
        if isSwipeEngaged { return true }
        return (timeSec - lastSwipeEndTimeSec) < 0.16
    }

    /// True if a kernel bottom-edge Home-Bar swipe-up (Mission Control F3) just cut off our
    /// bottom-bezel upward swipe within the last 0.65s.
    public func hasRecentBottomEdgeCutoff(at timeSec: Double) -> Bool {
        return (timeSec - lastBottomEdgeSwipeUpTimeSec) < 0.65
    }
}

// MARK: - 6 Mobile Sleep & Battery Iron Rules Power State Machine

public struct OPDCurtainPowerOutput: Equatable {
    public var windowOpaque: Bool
    public var staticBlackCover: Bool
    public var liveBlurVisible: Bool
    public var displayLinkActive: Bool
    public var clockTimerActive: Bool
    public var shouldStartFaceScan: Bool
    public var shouldCancelFaceScan: Bool
    public var shouldOrderOut: Bool
}

public struct OPDCurtainPowerState {
    public private(set) var phase: OPDCurtainPhase = .hidden
    public private(set) var screenOff: Bool = false
    public private(set) var lastHwEpoch: UInt64 = 0
    public private(set) var hasSeenEpoch: Bool = false
    public private(set) var scannedEpoch: UInt64 = 0
    public private(set) var hasScannedEpoch: Bool = false
    public private(set) var faceReady: Bool = false

    public init() {}

    public mutating func onLockActivated(screenOff: Bool, hwEpoch: UInt64, faceReady: Bool) -> OPDCurtainPowerOutput {
        self.faceReady = faceReady
        self.screenOff = screenOff
        self.lastHwEpoch = hwEpoch
        self.hasSeenEpoch = true
        self.hasScannedEpoch = false
        self.phase = faceReady ? .lockedCoverSheet : .pinDrawer

        if screenOff {
            // Iron Rule #2: Locked while screen already off -> immediate Three Zeros!
            return OPDCurtainPowerOutput(
                windowOpaque: true,
                staticBlackCover: true,
                liveBlurVisible: false,
                displayLinkActive: false,
                clockTimerActive: false,
                shouldStartFaceScan: false,
                shouldCancelFaceScan: true,
                shouldOrderOut: false
            )
        }
        // Iron Rule #3 & #5: Static opaque cover sheet (occludes desktop apps, 0 fps -> GPU IFPC)
        // Note: Do NOT auto-scan immediately on power-key lock while screen is still transitioning off;
        // wait for either real wake edge (screenOff 1->0) or explicit user tap / 380ms grace.
        return OPDCurtainPowerOutput(
            windowOpaque: true,
            staticBlackCover: false,
            liveBlurVisible: false,
            displayLinkActive: false,
            clockTimerActive: true,
            shouldStartFaceScan: false,
            shouldCancelFaceScan: false,
            shouldOrderOut: false
        )
    }

    /// Iron Rule #2: Immediate "Three Zeros" on hardware screenOff == 1.
    public mutating func onScreenOff(hwEpoch: UInt64) -> OPDCurtainPowerOutput {
        self.screenOff = true
        self.lastHwEpoch = hwEpoch
        self.hasSeenEpoch = true
        if phase != .hidden {
            phase = faceReady ? .lockedCoverSheet : .pinDrawer
        }
        return OPDCurtainPowerOutput(
            windowOpaque: true,
            staticBlackCover: true,
            liveBlurVisible: false,
            displayLinkActive: false,
            clockTimerActive: false,
            shouldStartFaceScan: false,
            shouldCancelFaceScan: true,
            shouldOrderOut: false
        )
    }

    /// Iron Rule #1: Hardware screenOff 1 -> 0 wake edge (immune to DarkWake!).
    /// Triggers at most ONE face scan per hardware epoch.
    public mutating func onHardwareWake(hwEpoch: UInt64, faceReady: Bool) -> OPDCurtainPowerOutput {
        self.faceReady = faceReady
        let wasOff = self.screenOff
        let epochChanged = !hasSeenEpoch || hwEpoch != lastHwEpoch
        self.screenOff = false
        self.lastHwEpoch = hwEpoch
        self.hasSeenEpoch = true

        guard phase != .hidden else {
            return OPDCurtainPowerOutput(
                windowOpaque: false, staticBlackCover: false, liveBlurVisible: false,
                displayLinkActive: false, clockTimerActive: false,
                shouldStartFaceScan: false, shouldCancelFaceScan: false, shouldOrderOut: true
            )
        }

        if phase == .dragging || phase == .animatingOut || phase == .animatingBack {
            phase = faceReady ? .lockedCoverSheet : .pinDrawer
        }

        let canAutoScan = faceReady &&
                          phase == .lockedCoverSheet &&
                          (wasOff || epochChanged) &&
                          (!hasScannedEpoch || scannedEpoch != hwEpoch)
        if canAutoScan {
            scannedEpoch = hwEpoch
            hasScannedEpoch = true
        }

        return OPDCurtainPowerOutput(
            windowOpaque: true,
            staticBlackCover: false,
            liveBlurVisible: false,
            displayLinkActive: false,
            clockTimerActive: true,
            shouldStartFaceScan: canAutoScan,
            shouldCancelFaceScan: false,
            shouldOrderOut: false
        )
    }

    /// Optional grace-window trigger if locked interactively on-screen (e.g. UI "立即锁屏" button,
    /// NOT power-button sleep) and screen stayed ON past 380ms.
    public mutating func onInitialGraceElapsed() -> OPDCurtainPowerOutput {
        guard phase == .lockedCoverSheet, !screenOff, faceReady else {
            return currentStaticOutput()
        }
        let canScan = !hasScannedEpoch || scannedEpoch != lastHwEpoch
        if canScan {
            scannedEpoch = lastHwEpoch
            hasScannedEpoch = true
        }
        var out = currentStaticOutput()
        out.shouldStartFaceScan = canScan
        return out
    }

    public mutating func onFaceVerified() -> OPDCurtainPowerOutput {
        guard (phase == .lockedCoverSheet || phase == .pinDrawer) && !screenOff else {
            return currentStaticOutput()
        }
        phase = .faceVerified
        // Still opaque & 0 fps until finger actually begins dragging upward! (Iron Rule #3 & #5)
        return currentStaticOutput()
    }

    public mutating func onFaceVerifiedExpired() -> OPDCurtainPowerOutput {
        guard phase == .faceVerified else { return currentStaticOutput() }
        phase = .lockedCoverSheet
        return currentStaticOutput()
    }

    public mutating func onShowPinDrawer() -> OPDCurtainPowerOutput {
        guard phase != .hidden else { return currentStaticOutput() }
        phase = .pinDrawer
        var out = currentStaticOutput()
        out.shouldCancelFaceScan = true
        return out
    }

    public mutating func onBackToCoverSheet() -> OPDCurtainPowerOutput {
        guard phase == .pinDrawer else { return currentStaticOutput() }
        phase = .lockedCoverSheet
        return currentStaticOutput()
    }

    /// If root curtain_unlock rejects/fails mid-flight, bounce curtain cleanly back to locked cover
    /// instead of ever uncovering the desktop while root opd-unlockd stays locked.
    public mutating func onUnlockCommitFailed() -> OPDCurtainPowerOutput {
        guard phase == .animatingOut else { return currentStaticOutput() }
        phase = .animatingBack
        return OPDCurtainPowerOutput(
            windowOpaque: false,
            staticBlackCover: false,
            liveBlurVisible: true,
            displayLinkActive: true,
            clockTimerActive: true,
            shouldStartFaceScan: false,
            shouldCancelFaceScan: false,
            shouldOrderOut: false
        )
    }

    /// Iron Rule #3 + #5: First frame of upward drag flips window to non-opaque & attaches 120Hz CADisplayLink.
    public mutating func onSwipeDragBegan() -> OPDCurtainPowerOutput {
        guard (phase == .faceVerified || phase == .animatingBack) && !screenOff else {
            return currentStaticOutput()
        }
        phase = .dragging
        return OPDCurtainPowerOutput(
            windowOpaque: false,
            staticBlackCover: false,
            liveBlurVisible: true,
            displayLinkActive: true,
            clockTimerActive: true,
            shouldStartFaceScan: false,
            shouldCancelFaceScan: false,
            shouldOrderOut: false
        )
    }

    public mutating func onSwipeReleased(commitDismiss: Bool) -> OPDCurtainPowerOutput {
        guard phase == .dragging else { return currentStaticOutput() }
        phase = commitDismiss ? .animatingOut : .animatingBack
        return OPDCurtainPowerOutput(
            windowOpaque: false,
            staticBlackCover: false,
            liveBlurVisible: true,
            displayLinkActive: true,
            clockTimerActive: true,
            shouldStartFaceScan: false,
            shouldCancelFaceScan: false,
            shouldOrderOut: false
        )
    }

    /// Iron Rule #3 + #5: Spring bounced back to y=0 -> restore opaque occlusion & detach CADisplayLink (0 fps).
    public mutating func onSpringBackCompleted() -> OPDCurtainPowerOutput {
        guard phase == .animatingBack else { return currentStaticOutput() }
        phase = .faceVerified
        return currentStaticOutput()
    }

    /// Iron Rule #5: Dismiss animation completed -> orderOut, detach CADisplayLink, 0% CPU/GPU on desktop.
    public mutating func onUnlockedAndDismissed() -> OPDCurtainPowerOutput {
        phase = .hidden
        hasScannedEpoch = false
        return OPDCurtainPowerOutput(
            windowOpaque: false,
            staticBlackCover: false,
            liveBlurVisible: false,
            displayLinkActive: false,
            clockTimerActive: false,
            shouldStartFaceScan: false,
            shouldCancelFaceScan: true,
            shouldOrderOut: true
        )
    }

    private func currentStaticOutput() -> OPDCurtainPowerOutput {
        if phase == .hidden {
            return OPDCurtainPowerOutput(
                windowOpaque: false, staticBlackCover: false, liveBlurVisible: false,
                displayLinkActive: false, clockTimerActive: false,
                shouldStartFaceScan: false, shouldCancelFaceScan: false, shouldOrderOut: true
            )
        }
        return OPDCurtainPowerOutput(
            windowOpaque: true,
            staticBlackCover: screenOff,
            liveBlurVisible: false,
            displayLinkActive: false,
            clockTimerActive: !screenOff,
            shouldStartFaceScan: false,
            shouldCancelFaceScan: false,
            shouldOrderOut: false
        )
    }
}

// MARK: - Iron Rule #6: Input Escape Shortcut Filter

public struct OPDCurtainKeyModifiers: OptionSet, Equatable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    public static let command = OPDCurtainKeyModifiers(rawValue: 1 << 0)
    public static let control = OPDCurtainKeyModifiers(rawValue: 1 << 1)
    public static let option  = OPDCurtainKeyModifiers(rawValue: 1 << 2)
    public static let shift   = OPDCurtainKeyModifiers(rawValue: 1 << 3)
}

public enum OPDCurtainShortcutFilter {
    // macOS virtual keycodes
    public static let kVKTab: UInt16        = 48
    public static let kVKSpace: UInt16      = 49
    public static let kVKEscape: UInt16     = 53
    public static let kVKQ: UInt16          = 12
    public static let kVKW: UInt16          = 13
    public static let kVKD: UInt16          = 2
    public static let kVKH: UInt16          = 4
    public static let kVKM: UInt16          = 46
    public static let kVKF3: UInt16         = 99   // Mission Control
    public static let kVKF4: UInt16         = 118  // Launchpad
    public static let kVKF11: UInt16        = 103  // Show Desktop
    public static let kVKLeftArrow: UInt16  = 123
    public static let kVKRightArrow: UInt16 = 124
    public static let kVKDownArrow: UInt16  = 125
    public static let kVKUpArrow: UInt16    = 126

    /// Returns true if the key event MUST be swallowed while the Hot Curtain is active
    /// to prevent escaping behind the lockscreen (Cmd+Tab, Cmd+Space, Cmd+Q, Mission Control, etc.).
    public static func shouldSwallow(keyCode: UInt16, modifiers: OPDCurtainKeyModifiers) -> Bool {
        // Any Command shortcut (Cmd+Tab, Cmd+Space, Cmd+Q, Cmd+W, Cmd+H, Cmd+M, Cmd+Opt+Esc, etc.)
        if modifiers.contains(.command) {
            return true
        }
        // Mission Control / Spaces switching (Ctrl + Arrows)
        if modifiers.contains(.control) &&
            (keyCode == kVKUpArrow || keyCode == kVKDownArrow ||
             keyCode == kVKLeftArrow || keyCode == kVKRightArrow) {
            return true
        }
        // Dedicated Mission Control / Launchpad / Show Desktop function keys
        if keyCode == kVKF3 || keyCode == kVKF4 || keyCode == kVKF11 {
            return true
        }
        return false
    }

    /// True for kernel bottom-bezel Home-Bar gesture shortcuts (Opd2515TouchGesture.h):
    ///   - Long swipe up -> kGestKeyMissionControl (F3 or Ctrl+Up)
    ///   - Medium swipe up -> kGestKeyDockToggle (Cmd+Opt+D)
    public static func isBottomBezelUnlockKey(keyCode: UInt16, modifiers: OPDCurtainKeyModifiers) -> Bool {
        if keyCode == kVKF3 && modifiers.isEmpty {
            return true
        }
        if keyCode == kVKUpArrow && modifiers == [.control] {
            return true
        }
        if keyCode == kVKD && modifiers == [.command, .option] {
            return true
        }
        return false
    }
}

/// Pure policy guarding macOS Dock auto-hide against accidental Cmd+Opt+D toggles
/// emitted by kernel bottom-bezel gestures while the Curtain Lock is active.
public enum OPDCurtainDockGuardPolicy {
    /// Returns the original `autohide` value to restore if it drifted while locked, or `nil` if unchanged.
    public static func targetAutoHideToRestore(wasAutoHide: Bool?, nowAutoHide: Bool?) -> Bool? {
        guard let was = wasAutoHide, let now = nowAutoHide, was != now else {
            return nil
        }
        return was
    }
}

// MARK: - Testable Face-Scan In-Flight & Cancellation Coordinator (Fixes [OPEN-1])

/// Separates the in-flight RPC slot (`activeScanId`) from the cancellation generation (`cancelGen`)
/// so a `screenOff` cancelling an active `verify_face` RPC can NEVER wedge `isInFlight == true`
/// when the cancelled RPC reply returns.
public struct OPDCurtainFaceScanCoordinator {
    public struct Ticket: Equatable, Sendable {
        public let scanId: UInt64
        public let cancelGen: UInt64
    }

    public struct CompletionDecision: Equatable {
        public let isCurrentValid: Bool
        public let shouldStartWakeRetry: Bool
    }

    private var nextScanId: UInt64 = 0
    private var activeScanId: UInt64? = nil
    private var cancelGen: UInt64 = 0
    private var pendingWakeRetry: Bool = false

    public var isInFlight: Bool { activeScanId != nil }

    public init() {}

    /// Reset for a brand new lock cycle (bumps cancelGen so stale replies from prior locks are ignored).
    public mutating func resetForNewLock() {
        cancelGen &+= 1
        activeScanId = nil
        pendingWakeRetry = false
    }

    /// Cancel any active scan on `screenOff` or teardown WITHOUT dropping `activeScanId` so the
    /// in-flight RPC reply still clears the slot cleanly upon arrival.
    public mutating func invalidateActiveScan() {
        cancelGen &+= 1
        pendingWakeRetry = false
    }

    /// Try to start a face scan. Returns a ticket if started, or `nil` if one is already in flight
    /// (recording a one-shot wake retry if `isHardwareWake == true`).
    public mutating func beginScan(isHardwareWake: Bool) -> Ticket? {
        if activeScanId != nil {
            if isHardwareWake { pendingWakeRetry = true }
            return nil
        }
        nextScanId &+= 1
        activeScanId = nextScanId
        pendingWakeRetry = false
        return Ticket(scanId: nextScanId, cancelGen: cancelGen)
    }

    /// Record completion of an RPC started with `ticket`.
    /// ALWAYS releases `activeScanId` when `ticket.scanId` matches, even if `cancelGen` was bumped by `screenOff`.
    public mutating func completeScan(_ ticket: Ticket, canRetryNow: Bool) -> CompletionDecision {
        if activeScanId == ticket.scanId {
            activeScanId = nil
        }
        let valid = (cancelGen == ticket.cancelGen)
        if pendingWakeRetry && activeScanId == nil && canRetryNow {
            pendingWakeRetry = false
            return CompletionDecision(isCurrentValid: false, shouldStartWakeRetry: true)
        }
        return CompletionDecision(isCurrentValid: valid, shouldStartWakeRetry: false)
    }
}

// MARK: - Testable Root/Client Unlock Commit Coordinator (Fixes [OPEN-2])

/// Coordinates asynchronous `curtain_unlock` / `verify_pin` / `verify_pattern` / `verify_native`
/// root unlocks against concurrent `screenOff` edges and 120Hz spring fly-off completion so
/// client Curtain Lock can NEVER stay stuck locked after root `opd-unlockd` has already unlocked.
public enum OPDCurtainUnlockCommitState: Equatable {
    case none
    case pending
    case succeeded
    case failed
}

public enum OPDCurtainUnlockCommitAction: Equatable {
    case none
    case finalizeDismissImmediately
    case bounceBack
    case waitForRpc
}

public struct OPDCurtainUnlockCommitCoordinator {
    public private(set) var state: OPDCurtainUnlockCommitState = .none
    public private(set) var waitingAtTop: Bool = false

    public init() {}

    public mutating func reset() {
        state = .none
        waitingAtTop = false
    }

    public mutating func beginRpc() {
        state = .pending
        waitingAtTop = false
    }

    /// Called when root ALREADY cleared curtain_lock (e.g. `verify_pin`/`pattern`/`native` ok==true).
    public mutating func markRootAlreadyUnlocked(isScreenOff: Bool) -> OPDCurtainUnlockCommitAction {
        state = .succeeded
        waitingAtTop = false
        return isScreenOff ? .finalizeDismissImmediately : .none
    }

    /// Called when `screenOff == true` arrives while Curtain Lock is active.
    /// - If root ALREADY succeeded unlocking, dismiss immediately (never revert to zombie locked cover!).
    /// - If `curtain_unlock` RPC is still in flight, keep `pending` + `waitingAtTop = true` so if root
    ///   commits it we dismiss immediately upon reply.
    public mutating func onScreenOff() -> OPDCurtainUnlockCommitAction {
        switch state {
        case .succeeded:
            reset()
            return .finalizeDismissImmediately
        case .pending:
            waitingAtTop = true
            return .none
        case .none, .failed:
            reset()
            return .none
        }
    }

    /// Called when the 120Hz fly-off spring reaches the top edge.
    public mutating func onFlyOffReachedTop() -> OPDCurtainUnlockCommitAction {
        switch state {
        case .succeeded:
            return .finalizeDismissImmediately
        case .failed:
            return .bounceBack
        case .pending, .none:
            waitingAtTop = true
            return .waitForRpc
        }
    }

    /// Called when `curtain_unlock` RPC returns.
    public mutating func onRpcReply(ok: Bool, isScreenOff: Bool, isAnimatingOut: Bool) -> OPDCurtainUnlockCommitAction {
        if ok {
            state = .succeeded
            if waitingAtTop || isScreenOff || !isAnimatingOut {
                waitingAtTop = false
                return .finalizeDismissImmediately
            }
            return .none
        }
        state = .failed
        waitingAtTop = false
        if isAnimatingOut && !isScreenOff {
            return .bounceBack
        }
        reset()
        return .none
    }
}

// MARK: - 120Hz Frame Pacing Telemetry Aggregator

public struct OPDCurtainSwipeMetrics: Equatable {
    public let frameCount: Int
    public let p50Ms: Double
    public let p95Ms: Double
    public let p99Ms: Double
    public let avgFps: Double
    public let droppedFramesOver10Ms: Int
}

public enum OPDCurtainMetricsCalc {
    public static func summarize(frameIntervalsMs: [Double]) -> OPDCurtainSwipeMetrics {
        guard !frameIntervalsMs.isEmpty else {
            return OPDCurtainSwipeMetrics(frameCount: 0, p50Ms: 0, p95Ms: 0, p99Ms: 0, avgFps: 0, droppedFramesOver10Ms: 0)
        }
        let sorted = frameIntervalsMs.sorted()
        func pct(_ p: Double) -> Double {
            let idx = min(sorted.count - 1, max(0, Int((Double(sorted.count - 1) * p).rounded())))
            return sorted[idx]
        }
        let sum = sorted.reduce(0.0, +)
        let avgMs = sum / Double(sorted.count)
        let avgFps = avgMs > 0.0 ? (1000.0 / avgMs) : 0.0
        let dropped = sorted.filter { $0 > 10.5 }.count
        return OPDCurtainSwipeMetrics(
            frameCount: sorted.count,
            p50Ms: pct(0.50),
            p95Ms: pct(0.95),
            p99Ms: pct(0.99),
            avgFps: avgFps,
            droppedFramesOver10Ms: dropped
        )
    }
}
