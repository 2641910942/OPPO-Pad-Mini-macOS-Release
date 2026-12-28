// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa

/// Direct-touch positions are normalized and rotation-corrected by OPDTouchBridge.
final class OPDSelectionTouchTracker {
    private var prevTouchCount = 0
    private var singleTouchActive = false
    private var singleTouchStartCocoa: NSPoint = .zero
    private var singleTouchCurrentCocoa: NSPoint = .zero
    private var singleTouchStartUptime: TimeInterval = 0
    private var singleTouchFiredVerticalScroll = false
    private(set) var isAnyFingerDown = false
    private(set) var lastTouchAnchorCocoa: NSPoint = .zero
    private(set) var lastTouchUptime: TimeInterval = 0

    /// Fire once per contact sequence so a held finger cannot undo mouse takeover.
    var onTouchBegan: (() -> Void)?
    /// Called when a 1-finger touch lifts. Never fires if gesture grew to 2+ fingers.
    var onSingleTouchLift: ((NSPoint, CGFloat, TimeInterval, Bool) -> Void)?
    /// Called immediately when a fast 1-finger vertical scroll swipe is detected (not a long-press selection drag).
    var onSingleFingerVerticalScroll: (() -> Void)?
    /// Called when 2 fingers touch down (e.g. two-finger scroll/zoom).
    var onTwoFingerTouchBegan: (() -> Void)?

    func reset() {
        prevTouchCount = 0
        singleTouchActive = false
        isAnyFingerDown = false
        lastTouchUptime = 0
        lastTouchAnchorCocoa = .zero
    }

    func update(_ points: [OPDTouchPoint]) {
        let count = points.count
        let now = ProcessInfo.processInfo.systemUptime
        isAnyFingerDown = (count > 0)
        if count > 0 || prevTouchCount > 0 { lastTouchUptime = now }
        if count > 0 && prevTouchCount == 0 { onTouchBegan?() }

        if count == 1 {
            let pt = points[0].position
            if prevTouchCount == 0 {
                singleTouchActive = true
                singleTouchStartCocoa = pt
                singleTouchCurrentCocoa = pt
                singleTouchStartUptime = now
                singleTouchFiredVerticalScroll = false
            } else if singleTouchActive {
                singleTouchCurrentCocoa = pt
                if !singleTouchFiredVerticalScroll {
                    let dx = pt.x - singleTouchStartCocoa.x
                    let dy = pt.y - singleTouchStartCocoa.y
                    let elapsed = now - singleTouchStartUptime
                    // Fast vertical swipe right after touchdown (< 450ms) = 1-finger direct-touch scroll (never a long-press text drag)
                    if elapsed < 0.45 && abs(dy) >= 28.0 && abs(dy) > abs(dx) * 1.5 {
                        singleTouchFiredVerticalScroll = true
                        onSingleFingerVerticalScroll?()
                    }
                }
            }
            lastTouchAnchorCocoa = pt
        } else if count >= 2 {
            if prevTouchCount < 2 && count == 2 {
                onTwoFingerTouchBegan?()
            }
            singleTouchActive = false
            singleTouchFiredVerticalScroll = false
        } else if count == 0 && singleTouchActive {
            singleTouchActive = false
            let dx = singleTouchCurrentCocoa.x - singleTouchStartCocoa.x
            let dy = singleTouchCurrentCocoa.y - singleTouchStartCocoa.y
            let dragDist = hypot(dx, dy)
            let wasVertScroll = singleTouchFiredVerticalScroll
                || (abs(dy) >= 26.0 && abs(dy) > abs(dx) * 1.5 && (now - singleTouchStartUptime) < 0.75)
            singleTouchFiredVerticalScroll = false
            let anchor = (dragDist >= 10.0)
                ? NSPoint(
                    x: (singleTouchStartCocoa.x + singleTouchCurrentCocoa.x) / 2.0,
                    y: max(singleTouchStartCocoa.y, singleTouchCurrentCocoa.y)
                )
                : singleTouchCurrentCocoa
            lastTouchAnchorCocoa = anchor
            onSingleTouchLift?(anchor, dragDist, now - singleTouchStartUptime, wasVertScroll)
        }

        prevTouchCount = count
    }

}
