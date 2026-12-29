// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for OPDCurtainCore.swift (Plan B 120Hz Curtain Lock physics,
// 6 Mobile Sleep/Battery Iron Rules power state machine, shortcut filter, and 120Hz metrics).

import Foundation

@main
struct CurtainHostTest {
    static var gPass = 0
    static var gFail = 0

    static func check(_ cond: Bool, _ msg: String) {
        if cond {
            gPass += 1
        } else {
            gFail += 1
            fputs("FAIL: \(msg)\n", stderr)
        }
    }

    static func main() {
        // 1. Velocity tracker over trailing 55ms window
        var vt = OPDCurtainVelocityTracker(windowSec: 0.055)
        vt.addSample(timeSec: 1.000, y: 0.0)
        vt.addSample(timeSec: 1.020, y: -20.0)
        vt.addSample(timeSec: 1.040, y: -60.0)
        vt.addSample(timeSec: 1.050, y: -80.0) // trailing 50ms: -80 / 0.05 = -1600 pt/s
        let v = vt.velocityPtPerSec()
        check(v < -1400.0 && v > -1800.0, "velocity tracker computes upward speed ~-1600 pt/s (got \(v))")

        // 2. Physics: rubberBand, dismiss thresholds, and 120Hz spring convergence < 350ms
        check(OPDCurtainPhysics.rubberBandY(-150, screenHeight: 1000) == -150, "upward drag unconstrained")
        check(OPDCurtainPhysics.rubberBandY(200, screenHeight: 1000) > 0 &&
              OPDCurtainPhysics.rubberBandY(200, screenHeight: 1000) <= 36, "downward drag rubber-banded")
        check(OPDCurtainPhysics.shouldCommitDismiss(translationY: -230, velocityY: -50, screenHeight: 1000),
              "distance >= 22% commits dismiss")
        check(OPDCurtainPhysics.shouldCommitDismiss(translationY: -35, velocityY: -900, screenHeight: 1000),
              "fast flick commits dismiss")
        check(!OPDCurtainPhysics.shouldCommitDismiss(translationY: -40, velocityY: -80, screenHeight: 1000),
              "small slow drag bounces back")

        // Simulate 120Hz spring fly-off from y=-120, vy=-1100 on 1008pt screen -> must settle < 350ms
        var x = -120.0
        var vel = -1100.0
        var frames = 0
        let dt120 = 1.0 / 120.0
        while frames < 60 {
            let (nx, nv, settled) = OPDCurtainPhysics.stepSpring(
                position: x, velocity: vel, target: -1032.0,
                stiffness: 380.0, damping: 39.0, dt: dt120, posEpsilon: 12.0, velEpsilon: 60.0
            )
            x = nx; vel = nv; frames += 1
            if settled || x <= -1008.0 * 0.96 { break }
        }
        let elapsedMs = Double(frames) * dt120 * 1000.0
        check(x <= -960.0 && elapsedMs < 350.0, "120Hz spring fly-off completes in <350ms (got \(Int(elapsedMs))ms)")

        // 3. 6 Mobile Sleep & Battery Iron Rules power state machine
        var ps = OPDCurtainPowerState()

        // Lock while screen ON (power key just pressed) -> opaque=true, 0fps, NO immediate scan yet
        let outLock = ps.onLockActivated(screenOff: false, hwEpoch: 10, faceReady: true)
        check(outLock.windowOpaque && !outLock.displayLinkActive && !outLock.liveBlurVisible && !outLock.shouldStartFaceScan,
              "initial lock is opaque, 0fps, and defers scan during power-key press")

        // Iron Rule #2: Screen turns off -> Three Zeros!
        let outOff = ps.onScreenOff(hwEpoch: 10)
        check(outOff.windowOpaque && outOff.staticBlackCover && !outOff.clockTimerActive &&
              !outOff.displayLinkActive && !outOff.liveBlurVisible && outOff.shouldCancelFaceScan,
              "screenOff enforces Three Zeros (0 timer, static black 0fps, cancel camera)")

        // Iron Rule #1: Real hardware wake (screenOff 1->0, epoch 11) -> strictly ONE auto face scan
        let outWake1 = ps.onHardwareWake(hwEpoch: 11, faceReady: true)
        check(outWake1.shouldStartFaceScan && outWake1.windowOpaque && !outWake1.displayLinkActive && outWake1.clockTimerActive,
              "real hardware wake triggers one-shot face scan while keeping opaque 0fps cover")

        // Duplicate wake notification on same epoch -> NEVER re-scans!
        let outWakeDup = ps.onHardwareWake(hwEpoch: 11, faceReady: true)
        check(!outWakeDup.shouldStartFaceScan, "same epoch never triggers duplicate face scan")

        // Face verified -> STILL opaque & 0fps until finger starts dragging!
        let outVer = ps.onFaceVerified()
        check(ps.phase == .faceVerified && outVer.windowOpaque && !outVer.displayLinkActive,
              "verified state stays opaque & 0fps until swipe drag begins")

        // Iron Rule #3 + #5: Drag begins -> flips opaque=false & attaches 120Hz CADisplayLink!
        let outDrag = ps.onSwipeDragBegan()
        check(!outDrag.windowOpaque && outDrag.liveBlurVisible && outDrag.displayLinkActive,
              "drag frame #1 flips opaque=false & activates 120Hz displayLink")

        // Release below threshold -> spring back -> settles -> restores opaque=true & detaches displayLink!
        _ = ps.onSwipeReleased(commitDismiss: false)
        let outBack = ps.onSpringBackCompleted()
        check(ps.phase == .faceVerified && outBack.windowOpaque && !outBack.displayLinkActive && !outBack.liveBlurVisible,
              "spring bounce-back restores opaque=true & 0fps displayLink off")

        // Drag again & commit -> unlock commit failure bounces back safely -> commit succeeds -> dismiss!
        _ = ps.onSwipeDragBegan()
        let outFly = ps.onSwipeReleased(commitDismiss: true)
        check(!outFly.windowOpaque && outFly.displayLinkActive, "fly-off keeps 120Hz active until settled")
        let outFailBounce = ps.onUnlockCommitFailed()
        check(ps.phase == .animatingBack && outFailBounce.displayLinkActive && !outFailBounce.shouldOrderOut,
              "rejected curtain_unlock bounces back instead of uncovering desktop")
        _ = ps.onSpringBackCompleted()
        _ = ps.onSwipeDragBegan()
        _ = ps.onSwipeReleased(commitDismiss: true)
        let outDone = ps.onUnlockedAndDismissed()
        check(ps.phase == .hidden && outDone.shouldOrderOut && !outDone.displayLinkActive && !outDone.clockTimerActive,
              "dismissed curtain orders out with 0fps & 0 timers")

        // Red->Green regression: .pinDrawer -> onBackToCoverSheet -> onFaceVerified (and direct verify from .pinDrawer)
        _ = ps.onLockActivated(screenOff: false, hwEpoch: 20, faceReady: true)
        _ = ps.onShowPinDrawer()
        check(ps.phase == .pinDrawer, "pinDrawer active")
        _ = ps.onBackToCoverSheet()
        check(ps.phase == .lockedCoverSheet, "onBackToCoverSheet restores lockedCoverSheet")
        _ = ps.onFaceVerified()
        check(ps.phase == .faceVerified, "face verify succeeds after returning from pinDrawer")
        _ = ps.onShowPinDrawer()
        _ = ps.onFaceVerified()
        check(ps.phase == .faceVerified, "direct face verify from pinDrawer transitions to faceVerified")
        _ = ps.onUnlockedAndDismissed()

        // 4. Iron Rule #6: Shortcut escape containment
        check(OPDCurtainShortcutFilter.shouldSwallow(keyCode: OPDCurtainShortcutFilter.kVKTab, modifiers: [.command]),
              "Cmd+Tab swallowed")
        check(OPDCurtainShortcutFilter.shouldSwallow(keyCode: OPDCurtainShortcutFilter.kVKSpace, modifiers: [.command]),
              "Cmd+Space swallowed")
        check(OPDCurtainShortcutFilter.shouldSwallow(keyCode: OPDCurtainShortcutFilter.kVKQ, modifiers: [.command]),
              "Cmd+Q swallowed")
        check(OPDCurtainShortcutFilter.shouldSwallow(keyCode: OPDCurtainShortcutFilter.kVKUpArrow, modifiers: [.control]),
              "Ctrl+Up Mission Control swallowed")
        check(OPDCurtainShortcutFilter.shouldSwallow(keyCode: OPDCurtainShortcutFilter.kVKF3, modifiers: []),
              "F3 Mission Control swallowed")
        check(!OPDCurtainShortcutFilter.shouldSwallow(keyCode: 18, modifiers: []),
              "plain digit '1' allowed for PIN entry")

        // 5. 120Hz frame pacing metrics aggregator
        let samples = Array(repeating: 8.33, count: 30) + [8.40, 8.28]
        let m = OPDCurtainMetricsCalc.summarize(frameIntervalsMs: samples)
        check(m.frameCount == 32 && m.droppedFramesOver10Ms == 0 && m.avgFps > 118.0 && m.p99Ms < 8.5,
              "120Hz metrics aggregator computes exact fps & p99")

        // 6. Rotation backdrop shield covers 100% of BOTH portrait (672x1008) & landscape (1008x672)
        //    under BOTH bottom-left and top-left WindowServer re-anchoring (zero desktop flash on rotate!)
        let bgL = OPDCurtainRotationShield.backdropRect(originX: 0, originY: 0, width: 1008, height: 672)
        // Bottom-left anchored after rotating to 672x1008
        check(bgL.minX <= 0 && bgL.maxX >= 1008 && bgL.minY <= 0 && bgL.maxY >= 1008,
              "rotation shield covers full 1008x1008 span from landscape")
        // Top-left anchored after rotating landscape (H=672) -> portrait (H=1008): y shifts by +(1008-672) = +336
        let shiftUp = 1008.0 - 672.0
        check(bgL.minY + shiftUp <= 0 && bgL.maxY + shiftUp >= 1008,
              "rotation shield covers portrait even under top-left WindowServer shift (+336)")
        // Top-left anchored after rotating portrait (H=1008) -> landscape (H=672): y shifts by -(1008-672) = -336
        let bgP = OPDCurtainRotationShield.backdropRect(originX: 0, originY: 0, width: 672, height: 1008)
        check(bgP.minY - shiftUp <= 0 && bgP.maxY - shiftUp >= 672 && bgP.minX <= 0 && bgP.maxX >= 1008,
              "rotation shield covers landscape even under top-left WindowServer shift (-336)")

        // 7. 120Hz hardware direct-touch swipe tracker (OPDCurtainTouchTracker)
        var tt = OPDCurtainTouchTracker()

        // 7a. Full-screen 1-finger upward swipe starting from middle of portrait screen (840x1260)
        let aDown = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 1, normX: 0.50, normY: 0.60)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 10.000,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        check(aDown == .ping && tt.isFingerDown && !tt.isSwipeEngaged, "touchdown pings without engaging swipe yet")
        // Small jitter (-4pt) stays unengaged so taps on buttons never hijack
        let aJitter = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 1, normX: 0.50, normY: 0.597)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 10.008,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        check(aJitter == .none && !tt.isSwipeEngaged, "4pt micro-jitter does not engage swipe")
        // Clear upward drag (-25pt) engages 1:1 drag immediately and suppresses AppKit click
        let aBegan = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 1, normX: 0.50, normY: 0.58)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 10.016,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        if case .dragBegan(let dy, _) = aBegan {
            check(dy < -20.0 && tt.isSwipeEngaged && tt.shouldSuppressAppKitClick(at: 10.016),
                  "upward drag engages 1:1 tracking and suppresses AppKit click")
        } else {
            check(false, "expected dragBegan, got \(aBegan)")
        }
        // Further upward move (-252pt) streams live dy at 120Hz
        let aMoved = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 1, normX: 0.51, normY: 0.40)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 10.048,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        if case .dragMoved(let dy, _) = aMoved {
            check(dy < -240.0 && dy > -265.0, "120Hz dragMoved reports exact -252pt upward delta (got \(dy))")
        } else {
            check(false, "expected dragMoved, got \(aMoved)")
        }
        // Lift -> dragEnded with full dy, clears finger state, briefly suppresses synthetic AppKit mouseUp
        let aUp = tt.processFrame(
            contacts: [], cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 10.056,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        if case .dragEnded(let dy, _, let cancelled) = aUp {
            check(!cancelled && dy < -240.0 && !tt.isFingerDown && !tt.isSwipeEngaged &&
                  tt.shouldSuppressAppKitClick(at: 10.10) && !tt.shouldSuppressAppKitClick(at: 10.30),
                  "lift emits final dy, resets state cleanly, and briefly suppresses synthetic click")
        } else {
            check(false, "expected dragEnded, got \(aUp)")
        }

        // 7b. Horizontal drag does NOT hijack swipe; pure tap lifts cleanly with .none
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 2, normX: 0.40, normY: 0.50)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 11.000,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        let aHoriz = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 2, normX: 0.55, normY: 0.49)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 11.030,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        let aHorizUp = tt.processFrame(
            contacts: [], cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 11.050,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        check(aHoriz == .none && aHorizUp == .none && !tt.isSwipeEngaged, "horizontal motion does not hijack curtain swipe")

        // 7c. Multi-finger (2 fingers) cancels active drag and NEVER stalls subsequent 1-finger swipe
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 3, normX: 0.50, normY: 0.70)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.000,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 3, normX: 0.50, normY: 0.65)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.020,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        let a2f = tt.processFrame(
            contacts: [
                OPDCurtainTouchSample(contactID: 3, normX: 0.50, normY: 0.64),
                OPDCurtainTouchSample(contactID: 4, normX: 0.60, normY: 0.64),
            ],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.030,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        if case .dragEnded(let dy, _, let cancelled) = a2f {
            check(cancelled && dy < -50.0 && !tt.isSwipeEngaged,
                  "[OPEN-B] 2nd finger cancels active drag cleanly without 0.2x teleport (dy=\(dy))")
        } else {
            check(false, "expected cancelled dragEnded on 2nd finger, got \(a2f)")
        }
        // Remaining 1 finger still down waits for all-lift, then full lift unlocks next swipe cleanly
        let aWait = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 3, normX: 0.50, normY: 0.50)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.050,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        _ = tt.processFrame(
            contacts: [], cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.070,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        let aNext = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 5, normX: 0.50, normY: 0.70)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.200,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        check(aWait == .none && aNext == .ping, "after multi-finger lift, next 1-finger swipe works with zero stall")
        _ = tt.processFrame(
            contacts: [], cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.220,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )

        // 7c2. [OPEN-B] Contact-ID swap mid-engaged swipe without intervening 0-contact frame MUST emit
        //      cancelled dragEnded (never leaving controller wedged in .dragging!) and wait for all-lift.
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 21, normX: 0.50, normY: 0.70)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.500,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 21, normX: 0.50, normY: 0.62)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.520,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        let aSwap = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 22, normX: 0.50, normY: 0.60)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.530,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        if case .dragEnded(let dy, _, let cancelled) = aSwap {
            check(cancelled && dy < -90.0 && !tt.isSwipeEngaged,
                  "[OPEN-B] contact-ID swap mid-drag emits cancelled dragEnded with real dy (no stuck .dragging)")
        } else {
            check(false, "expected cancelled dragEnded on contact-ID swap, got \(aSwap)")
        }
        _ = tt.processFrame(
            contacts: [], cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 12.550,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )

        // 7d. Locked cover sheet (not yet verified) swipe up reveals PIN drawer
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 6, normX: 0.50, normY: 0.80)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 13.000,
            canSwipeUnlock: false, canSwipeUpToPin: true
        )
        let aPin = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 6, normX: 0.50, normY: 0.74)],
            cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 13.040,
            canSwipeUnlock: false, canSwipeUpToPin: true
        )
        check(aPin == .revealPinDrawer, "unverified cover sheet upward swipe reveals PIN drawer")
        _ = tt.processFrame(
            contacts: [], cancelled: false, screenWidth: 840, screenHeight: 1260, timeSec: 13.060,
            canSwipeUnlock: false, canSwipeUpToPin: false
        )

        // 7e. Bottom-bezel kernel cutoff: 1-finger upward swipe starting in bottom 6.5% bezel cancelled by
        //     kernel directEdgeZone==1 commits 120Hz unlock directly (or reveals PIN drawer if unverified),
        //     while a horizontal bottom-edge swipe or tap does NOT false-commit!
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 7, normX: 0.50, normY: 0.985)],
            cancelled: false, screenWidth: 1260, screenHeight: 840, timeSec: 14.000,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        let aBezelBegan = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 7, normX: 0.50, normY: 0.970)],
            cancelled: false, screenWidth: 1260, screenHeight: 840, timeSec: 14.012,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        let aBezelCancel = tt.processFrame(
            contacts: [], cancelled: true, screenWidth: 1260, screenHeight: 840, timeSec: 14.020,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        if case .dragBegan = aBezelBegan, case .bottomBezelSwipeUpCommit(let dy, _) = aBezelCancel {
            check(dy <= -10.0 && tt.hasRecentBottomEdgeCutoff(at: 14.15) && !tt.hasRecentBottomEdgeCutoff(at: 15.0),
                  "bottom-bezel kernel cancel after upward swipe commits unlock immediately and flags cutoff")
        } else {
            check(false, "expected bottomBezelSwipeUpCommit, got began=\(aBezelBegan) cancel=\(aBezelCancel)")
        }

        // 7f. Bottom-bezel kernel cancel when NOT verified yet reveals PIN drawer cleanly
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 8, normX: 0.50, normY: 0.985)],
            cancelled: false, screenWidth: 1260, screenHeight: 840, timeSec: 15.000,
            canSwipeUnlock: false, canSwipeUpToPin: true
        )
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 8, normX: 0.50, normY: 0.970)],
            cancelled: false, screenWidth: 1260, screenHeight: 840, timeSec: 15.012,
            canSwipeUnlock: false, canSwipeUpToPin: true
        )
        let aBezelPin = tt.processFrame(
            contacts: [], cancelled: true, screenWidth: 1260, screenHeight: 840, timeSec: 15.020,
            canSwipeUnlock: false, canSwipeUpToPin: true
        )
        check(aBezelPin == .revealPinDrawer, "unverified bottom-bezel upward cutoff reveals PIN drawer")

        // 7g. Horizontal bottom-bezel swipe cancelled by kernel does NOT false-commit unlock!
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 9, normX: 0.40, normY: 0.985)],
            cancelled: false, screenWidth: 1260, screenHeight: 840, timeSec: 16.000,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        _ = tt.processFrame(
            contacts: [OPDCurtainTouchSample(contactID: 9, normX: 0.50, normY: 0.974)],
            cancelled: false, screenWidth: 1260, screenHeight: 840, timeSec: 16.016,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        let aBezelHoriz = tt.processFrame(
            contacts: [], cancelled: true, screenWidth: 1260, screenHeight: 840, timeSec: 16.024,
            canSwipeUnlock: true, canSwipeUpToPin: false
        )
        check(aBezelHoriz == .none, "horizontal bottom-bezel swipe never false-commits unlock")

        // 8. Bottom-bezel unlock hotkey detection & Dock auto-hide guard policy
        check(OPDCurtainShortcutFilter.isBottomBezelUnlockKey(
                keyCode: OPDCurtainShortcutFilter.kVKF3, modifiers: []),
              "F3 recognized as bottom-bezel Mission Control hotkey")
        check(OPDCurtainShortcutFilter.isBottomBezelUnlockKey(
                keyCode: OPDCurtainShortcutFilter.kVKUpArrow, modifiers: [.control]),
              "Ctrl+Up recognized as bottom-bezel Mission Control hotkey")
        check(OPDCurtainShortcutFilter.isBottomBezelUnlockKey(
                keyCode: OPDCurtainShortcutFilter.kVKD, modifiers: [.command, .option]),
              "Cmd+Opt+D recognized as bottom-bezel Dock toggle hotkey")
        check(!OPDCurtainShortcutFilter.isBottomBezelUnlockKey(
                keyCode: OPDCurtainShortcutFilter.kVKD, modifiers: [.command]),
              "plain Cmd+D is NOT treated as bottom-bezel hotkey")
        check(OPDCurtainDockGuardPolicy.targetAutoHideToRestore(wasAutoHide: false, nowAutoHide: true) == false,
              "Dock autohide accidentally flipped false->true during lock restores to false")
        check(OPDCurtainDockGuardPolicy.targetAutoHideToRestore(wasAutoHide: true, nowAutoHide: false) == true,
              "Dock autohide accidentally flipped true->false during lock restores to true")
        check(OPDCurtainDockGuardPolicy.targetAutoHideToRestore(wasAutoHide: false, nowAutoHide: false) == nil,
              "unchanged Dock autohide requires no restore write")
        check(OPDCurtainDockGuardPolicy.targetAutoHideToRestore(wasAutoHide: nil, nowAutoHide: true) == nil,
              "missing pre-lock snapshot never overwrites user Dock setting")

        // 9. [OPEN-1] Red->Green: OPDCurtainFaceScanCoordinator MUST NOT wedge isInFlight on screenOff
        var scanCoord = OPDCurtainFaceScanCoordinator()
        guard let t1 = scanCoord.beginScan(isHardwareWake: true) else {
            check(false, "initial hw_wake scan must start")
            exit(1)
        }
        check(scanCoord.isInFlight, "scan 1 is in flight")
        // Display turns off while scan 1 is in flight -> invalidates cancelGen without leaking slot
        scanCoord.invalidateActiveScan()
        check(scanCoord.isInFlight, "slot stays occupied while cancelled RPC drains")
        // Fast wake before cancelled RPC returns -> queues 1 pending wake retry
        check(scanCoord.beginScan(isHardwareWake: true) == nil, "wake while draining queues retry instead of overlapping")
        // Cancelled RPC finally returns -> MUST release isInFlight AND trigger queued wake retry!
        let d1 = scanCoord.completeScan(t1, canRetryNow: true)
        check(!scanCoord.isInFlight && !d1.isCurrentValid && d1.shouldStartWakeRetry,
              "[OPEN-1] cancelled RPC clears inFlight slot and launches queued hw_wake retry")
        // Retry scan starts and completes validly
        guard let t2 = scanCoord.beginScan(isHardwareWake: false) else {
            check(false, "retry scan must start after cancelled RPC released slot")
            exit(1)
        }
        let d2 = scanCoord.completeScan(t2, canRetryNow: true)
        check(!scanCoord.isInFlight && d2.isCurrentValid && !d2.shouldStartWakeRetry,
              "retry scan completes validly with clean slot")

        // 10. [OPEN-2] Red->Green: OPDCurtainUnlockCommitCoordinator prevents zombie curtain on screenOff races
        var uc = OPDCurtainUnlockCommitCoordinator()
        // Path A: screenOff arrives while curtain_unlock RPC is still in flight -> root commits -> MUST dismiss immediately!
        uc.beginRpc()
        check(uc.onScreenOff() == .none && uc.state == .pending && uc.waitingAtTop,
              "screenOff during pending curtain_unlock keeps waitingAtTop armed")
        check(uc.onRpcReply(ok: true, isScreenOff: true, isAnimatingOut: false) == .finalizeDismissImmediately,
              "[OPEN-2 Path A] root curtain_unlock success after screenOff dismisses immediately (no zombie lock)")
        // Path A2: screenOff arrives AFTER root already confirmed curtain_unlock (during 220ms fly-off)
        uc.reset()
        uc.beginRpc()
        check(uc.onRpcReply(ok: true, isScreenOff: false, isAnimatingOut: true) == .none,
              "normal RPC success lets 120Hz fly-off finish")
        check(uc.onScreenOff() == .finalizeDismissImmediately,
              "[OPEN-2 Path A2] screenOff during post-commit fly-off dismisses immediately")
        // Path A3: screenOff arrives during pending curtain_unlock and root rejects -> resets cleanly, stays locked
        uc.reset()
        uc.beginRpc()
        _ = uc.onScreenOff()
        check(uc.onRpcReply(ok: false, isScreenOff: true, isAnimatingOut: false) == .none && uc.state == .none,
              "rejected curtain_unlock after screenOff resets cleanly without bounce")
        // Path B: verify_pin/pattern/native succeeded in root while screenOff happened -> MUST dismiss immediately!
        uc.reset()
        check(uc.markRootAlreadyUnlocked(isScreenOff: true) == .finalizeDismissImmediately,
              "[OPEN-2 Path B] root secret unlock racing screenOff dismisses immediately")
        uc.reset()
        check(uc.markRootAlreadyUnlocked(isScreenOff: false) == .none,
              "normal root secret unlock runs 120Hz fly-off")
        check(uc.onScreenOff() == .finalizeDismissImmediately,
              "[OPEN-2 Path B2] screenOff during post-PIN fly-off dismisses immediately")

        print("curtain_host_test: PASS=\(gPass) FAIL=\(gFail)")
        exit(gFail == 0 ? 0 : 1)
    }
}
