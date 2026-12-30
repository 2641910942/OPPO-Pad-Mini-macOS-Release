// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit geometry & interaction logic shared by:
//   - OPDRotationWindowAdapter (auto-adapt active resizable window after rotation)
//   - OPDFocusMonitor (double-tap focused input area to show virtual keyboard)
//   - Host-side Gate C unit tests (tests/interaction_core_swift_test.swift)

import ApplicationServices
import CoreGraphics
import Foundation

struct OPDTouchPoint {
    let id: UInt8
    let position: CGPoint
}

/// AppKit can briefly report zero screens during wake or display reconfiguration.
func opdScreen<Screen>(at point: CGPoint, screens: [Screen], main: Screen?, frame: (Screen) -> CGRect) -> Screen? {
    guard let first = screens.first else { return nil }
    return screens.first { frame($0).contains(point) } ?? main ?? first
}

// MARK: - Display Rotation & Coordinate Helpers

public func opdNormalizeRotationDeg(_ deg: Int) -> Int {
    let m = ((deg % 360) + 360) % 360
    switch m {
    case 45..<135:  return 90
    case 135..<225: return 180
    case 225..<315: return 270
    default:        return 0
    }
}

public func opdIsLandscapeRotation(_ deg: Int) -> Bool {
    opdNormalizeRotationDeg(deg) % 180 != 0
}

/// Converts a Quartz global top-left-origin rect to AppKit global bottom-left-origin coordinates.
/// `primaryScreenMaxY` is the height (`frame.maxY`) of the primary display (`NSScreen.screens.first`).
public func opdQuartzToAppKitRect(_ quartzRect: CGRect, primaryScreenMaxY: CGFloat) -> CGRect {
    guard !quartzRect.isNull else { return .zero }
    return CGRect(
        x: quartzRect.origin.x,
        y: primaryScreenMaxY - quartzRect.origin.y - quartzRect.size.height,
        width: quartzRect.size.width,
        height: quartzRect.size.height
    )
}

/// Converts an AppKit global bottom-left-origin rect to Quartz global top-left-origin coordinates.
public func opdAppKitToQuartzRect(_ appKitRect: CGRect, primaryScreenMaxY: CGFloat) -> CGRect {
    guard !appKitRect.isNull else { return .zero }
    return CGRect(
        x: appKitRect.origin.x,
        y: primaryScreenMaxY - appKitRect.origin.y - appKitRect.size.height,
        width: appKitRect.size.width,
        height: appKitRect.size.height
    )
}

// MARK: - Active Window Rotation Adaptation

public func opdIsAdaptableWindow(
    role: String,
    subrole: String,
    isMinimized: Bool,
    isFullScreen: Bool,
    isSizeSettable: Bool
) -> Bool {
    guard isSizeSettable, !isMinimized, !isFullScreen else { return false }
    if !role.isEmpty && role != "AXWindow" { return false }
    if !subrole.isEmpty && subrole != "AXStandardWindow" { return false }
    return true
}

public func opdShouldTriggerRotationAdapt(
    oldDeg: Int,
    newDeg: Int,
    oldVisible: CGRect,
    newVisible: CGRect
) -> Bool {
    guard oldVisible.width >= 200, oldVisible.height >= 200,
          newVisible.width >= 200, newVisible.height >= 200 else {
        return false
    }
    return opdNormalizeRotationDeg(oldDeg) != opdNormalizeRotationDeg(newDeg)
}

/// Computes the adapted frame for a resizable window (in a uniform coordinate space such as AppKit)
/// when the display rotates from `oldVisible` to `newVisible`.
/// Returns `nil` if the window already matches the target within `2 pt` on every edge.
public func opdComputeAdaptedWindowFrame(
    current: CGRect,
    oldVisible: CGRect,
    newVisible: CGRect
) -> CGRect? {
    guard current.width >= 40, current.height >= 40,
          oldVisible.width >= 200, oldVisible.height >= 200,
          newVisible.width >= 200, newVisible.height >= 200 else {
        return nil
    }

    let sameDims = abs(oldVisible.width - newVisible.width) <= 4.0
        && abs(oldVisible.height - newVisible.height) <= 4.0

    let targetW: CGFloat
    let targetH: CGFloat
    let targetX: CGFloat
    let targetY: CGFloat

    if sameDims {
        // Same-orientation rotation (e.g. 90 <-> 270 or 0 <-> 180): keep frame unless out of bounds.
        let tol: CGFloat = 2.0
        let fits = current.minX >= newVisible.minX - tol
            && current.maxX <= newVisible.maxX + tol
            && current.minY >= newVisible.minY - tol
            && current.maxY <= newVisible.maxY + tol
        if fits { return nil }
        targetW = round(min(current.width, newVisible.width))
        targetH = round(min(current.height, newVisible.height))
        targetX = round(min(max(current.minX, newVisible.minX), newVisible.maxX - targetW))
        targetY = round(min(max(current.minY, newVisible.minY), newVisible.maxY - targetH))
    } else {
        let ratioW = min(max(current.width / oldVisible.width, 0.0), 1.5)
        let ratioH = min(max(current.height / oldVisible.height, 0.0), 1.5)
        let nearFullW = ratioW >= 0.90 || current.width >= oldVisible.width - 24.0
        let nearFullH = ratioH >= 0.86 || current.height >= oldVisible.height - 24.0
        let nearFullBoth = (ratioW >= 0.88 && ratioH >= 0.82)
            || (current.width >= oldVisible.width - 24.0 && current.height >= oldVisible.height - 24.0)

        if nearFullBoth {
            targetW = round(newVisible.width)
            targetH = round(newVisible.height)
            targetX = round(newVisible.minX)
            targetY = round(newVisible.minY)
        } else {
            let minW = min(newVisible.width, min(current.width, 360.0))
            let minH = min(newVisible.height, min(current.height, 320.0))

            if nearFullW {
                targetW = round(newVisible.width)
                let scaledH = round(newVisible.height * min(ratioH, 1.0))
                targetH = min(round(newVisible.height), max(scaledH, round(minH)))
            } else if nearFullH {
                targetH = round(newVisible.height)
                let scaledW = round(newVisible.width * min(ratioW, 1.0))
                targetW = min(round(newVisible.width), max(scaledW, round(minW)))
            } else {
                let scaledW = round(newVisible.width * min(ratioW, 1.0))
                let scaledH = round(newVisible.height * min(ratioH, 1.0))
                targetW = min(round(newVisible.width), max(scaledW, round(minW)))
                targetH = min(round(newVisible.height), max(scaledH, round(minH)))
            }

            let oldSlackX = oldVisible.width - current.width
            let oldSlackY = oldVisible.height - current.height
            let relX: CGFloat = oldSlackX > 1.0
                ? min(max((current.minX - oldVisible.minX) / oldSlackX, 0.0), 1.0)
                : 0.5
            let relY: CGFloat = oldSlackY > 1.0
                ? min(max((current.minY - oldVisible.minY) / oldSlackY, 0.0), 1.0)
                : 0.5

            let newSlackX = max(0.0, newVisible.width - targetW)
            let newSlackY = max(0.0, newVisible.height - targetH)
            targetX = round(min(max(newVisible.minX + relX * newSlackX, newVisible.minX), newVisible.maxX - targetW))
            targetY = round(min(max(newVisible.minY + relY * newSlackY, newVisible.minY), newVisible.maxY - targetH))
        }
    }

    let result = CGRect(x: targetX, y: targetY, width: targetW, height: targetH)
    if abs(result.minX - current.minX) < 2.0
        && abs(result.minY - current.minY) < 2.0
        && abs(result.width - current.width) < 2.0
        && abs(result.height - current.height) < 2.0 {
        return nil
    }
    return result
}

/// After attempting to resize a window, an app may enforce a larger `minSize` than requested.
/// Returns a clamped origin (keeping the top-left / visible portion on screen) if `actual`
/// overflows `targetVisible` by more than `2 pt`.
public func opdClampOriginAfterResize(actual: CGRect, targetVisible: CGRect) -> CGPoint? {
    guard actual.width >= 1, actual.height >= 1,
          targetVisible.width >= 1, targetVisible.height >= 1 else {
        return nil
    }
    let clampedX: CGFloat
    if actual.width >= targetVisible.width {
        clampedX = targetVisible.minX
    } else {
        clampedX = min(max(actual.minX, targetVisible.minX), targetVisible.maxX - actual.width)
    }

    let clampedY: CGFloat
    if actual.height >= targetVisible.height {
        // In AppKit coords, maxY is the top edge (title bar); keep top edge pinned at visible maxY.
        clampedY = targetVisible.maxY - actual.height
    } else {
        clampedY = min(max(actual.minY, targetVisible.minY), targetVisible.maxY - actual.height)
    }

    let rx = round(clampedX)
    let ry = round(clampedY)
    if abs(rx - actual.minX) < 2.0 && abs(ry - actual.minY) < 2.0 {
        return nil
    }
    return CGPoint(x: rx, y: ry)
}

// MARK: - Portrait Secondary Window (AXSheet / AXDialog / Oversized Panel) Overflow Fit

public enum OPDSecondaryWindowKind: Equatable, Sendable {
    /// Attached modal sheet (AppKit `AXSheet`), bound to a parent window and not independently draggable.
    case sheet
    /// Modal or auxiliary dialog (`AXDialog` / `AXSystemDialog`), which may be resizable and/or movable.
    case dialog
    /// Standalone top-level window/panel (e.g. macOS 27 `NSOpenPanel` opened via Cmd+O) whose width
    /// physically exceeds the portrait visible frame width.
    case oversizedPanel
}

public struct OPDSecondaryWindowAdjustment: Equatable, Sendable {
    public let targetSecondaryFrame: CGRect?
    public let targetParentFrame: CGRect?

    public init(targetSecondaryFrame: CGRect?, targetParentFrame: CGRect?) {
        self.targetSecondaryFrame = targetSecondaryFrame
        self.targetParentFrame = targetParentFrame
    }
}

/// Geometry state for the floating horizontal pan HUD shown ONLY when a secondary window or panel
/// enforces a hard minimum width wider than the portrait screen (e.g. macOS 27 `NSOpenPanel` `1059 pt`
/// on an `840 pt` portrait display) and cannot be shrunk to fit.
public struct OPDSecondaryPanState: Equatable, Sendable {
    public let secondaryFrame: CGRect
    public let visibleFrame: CGRect
    /// Negative deltaX required to align the secondary window's right edge with `visibleFrame.maxX`
    /// (revealing right-side action buttons such as Cancel / Open and Search).
    public let minDeltaX: CGFloat
    /// Positive deltaX required to align the secondary window's left edge with `visibleFrame.minX`
    /// (revealing the left sidebar).
    public let maxDeltaX: CGFloat
    /// Normalized viewport position in `[0, 1]`: `0` = viewing left edge, `1` = viewing right edge.
    public let progress: CGFloat
    /// Viewport width fraction `visibleFrame.width / secondaryFrame.width` in `(0, 1]`.
    public let visibleFraction: CGFloat
    /// Suggested non-overlapping AppKit screen frame for the floating pan capsule.
    public let hudFrame: CGRect

    public init(
        secondaryFrame: CGRect,
        visibleFrame: CGRect,
        minDeltaX: CGFloat,
        maxDeltaX: CGFloat,
        progress: CGFloat,
        visibleFraction: CGFloat,
        hudFrame: CGRect
    ) {
        self.secondaryFrame = secondaryFrame
        self.visibleFrame = visibleFrame
        self.minDeltaX = minDeltaX
        self.maxDeltaX = maxDeltaX
        self.progress = progress
        self.visibleFraction = visibleFraction
        self.hudFrame = hudFrame
    }
}

/// Classifies an AX element as a secondary modal surface (sheet, dialog, or oversized standalone panel)
/// eligible for portrait overflow recovery. Returns `nil` for standard windows that fit within
/// `visibleFrame.width`, menus, popovers, or minimized/fullscreen windows.
public func opdClassifySecondaryWindow(
    role: String,
    subrole: String,
    isMinimized: Bool,
    isFullScreen: Bool,
    frame: CGRect? = nil,
    visibleFrame: CGRect? = nil
) -> OPDSecondaryWindowKind? {
    guard !isMinimized, !isFullScreen else { return nil }
    if role == "AXSheet" || subrole == "AXSheet" {
        return .sheet
    }
    if (role.isEmpty || role == "AXWindow")
        && (subrole == "AXDialog" || subrole == "AXSystemDialog") {
        return .dialog
    }
    if let frame, let vf = visibleFrame,
       vf.width >= 200,
       (role.isEmpty || role == "AXWindow"),
       (subrole.isEmpty || subrole == "AXStandardWindow" || subrole == "AXFloatingWindow"),
       frame.width > vf.width + 2.0,
       frame.height >= 120.0 {
        return .oversizedPanel
    }
    return nil
}

/// Enables event-driven secondary-window overflow monitoring only in portrait / narrow-width orientations
/// so landscape desktop usage stays at zero extra AX observer overhead.
public func opdShouldMonitorSecondaryOverflow(
    rotationDeg: Int,
    visibleFrame: CGRect
) -> Bool {
    guard visibleFrame.width >= 200, visibleFrame.height >= 200 else { return false }
    if !opdIsLandscapeRotation(rotationDeg) {
        return true
    }
    return visibleFrame.width < visibleFrame.height
}

/// Phase 1: computes a shrunk target size for a resizable secondary window/panel whose width or
/// height exceeds `visibleFrame` (inset by `margin`). Callers should apply this resize first and
/// read back the actual frame before calling `opdComputeSecondaryPositionFit`, because some macOS
/// panels (notably `NSOpenPanel` / Powerbox `NSRemoteView` with hard `minSize = 1059x266`) refuse
/// to shrink below their minimum width.
public func opdComputeSecondaryResizeTarget(
    secondary: CGRect,
    secondarySizeSettable: Bool,
    visibleFrame: CGRect,
    margin: CGFloat = 8.0
) -> CGSize? {
    guard secondarySizeSettable,
          secondary.width >= 40, secondary.height >= 40,
          visibleFrame.width >= 200, visibleFrame.height >= 200 else {
        return nil
    }
    let safeMargin = max(0.0, min(margin, min(visibleFrame.width, visibleFrame.height) * 0.1))
    let maxW = max(160.0, visibleFrame.width - safeMargin * 2.0)
    let maxH = max(160.0, visibleFrame.height - safeMargin * 2.0)

    let newW = (secondary.width > maxW + 2.0) ? round(maxW) : secondary.width
    let newH = (secondary.height > maxH + 2.0) ? round(maxH) : secondary.height
    guard abs(newW - secondary.width) >= 2.0 || abs(newH - secondary.height) >= 2.0 else {
        return nil
    }
    return CGSize(width: newW, height: newH)
}

/// Phase 2: computes position clamping (in uniform AppKit bottom-left coordinates) using the ACTUAL
/// post-resize secondary frame.
///
/// Key guarantees:
///   - If `actualSecondary` fits within `visibleFrame` (±2 pt), returns `nil`.
///   - If `actualSecondary.width > visibleFrame.width` (an unshrinkable panel such as macOS 27
///     `NSOpenPanel` at `1059 pt` on an `840 pt` portrait screen):
///       * Eliminates wasted off-screen gaps (never leaves `minX > visibleFrame.minX` while right
///         overflows, or `maxX < visibleFrame.maxX` while left overflows).
///       * When already spanning the entire viewport width (`minX <= visibleFrame.minX` and
///         `maxX >= visibleFrame.maxX`), preserves the user's current horizontal pan offset (`dx = 0`)
///         instead of fighting manual panning or centering into double-sided clipping.
///   - If `actualSecondary.width <= visibleFrame.width`, shifts the movable panel or attached sheet's
///     parent window so the entire secondary surface sits cleanly inside `visibleFrame`.
public func opdComputeSecondaryPositionFit(
    actualSecondary: CGRect,
    kind: OPDSecondaryWindowKind,
    secondaryPosSettable: Bool,
    parent: CGRect?,
    parentSizeSettable: Bool,
    parentPosSettable: Bool,
    visibleFrame: CGRect,
    margin: CGFloat = 8.0,
    preferLeftAlignWhenDoubleClipped: Bool = false
) -> OPDSecondaryWindowAdjustment? {
    guard actualSecondary.width >= 40, actualSecondary.height >= 40,
          visibleFrame.width >= 200, visibleFrame.height >= 200 else {
        return nil
    }

    let tol: CGFloat = 2.0
    let safeMargin = max(0.0, min(margin, min(visibleFrame.width, visibleFrame.height) * 0.1))

    // Compute minimal horizontal deltaX needed to eliminate illegal gaps or edge overflow.
    let dx: CGFloat
    if actualSecondary.width > visibleFrame.width + tol {
        if actualSecondary.minX > visibleFrame.minX + tol {
            dx = visibleFrame.minX - actualSecondary.minX
        } else if actualSecondary.maxX < visibleFrame.maxX - tol {
            dx = visibleFrame.maxX - actualSecondary.maxX
        } else if preferLeftAlignWhenDoubleClipped
            && actualSecondary.minX < visibleFrame.minX - tol
            && actualSecondary.maxX > visibleFrame.maxX + tol {
            // Freshly opened oversized surface clipped on BOTH left and right edges (e.g. -110..949):
            // align cleanly to the left edge so the sidebar is unobstructed while the Pan Pill handles panning.
            dx = visibleFrame.minX - actualSecondary.minX
        } else {
            dx = 0.0
        }
    } else {
        let effMX = min(safeMargin, (visibleFrame.width - actualSecondary.width) * 0.5)
        if actualSecondary.maxX > visibleFrame.maxX + tol {
            dx = (visibleFrame.maxX - effMX) - actualSecondary.maxX
        } else if actualSecondary.minX < visibleFrame.minX - tol {
            dx = (visibleFrame.minX + effMX) - actualSecondary.minX
        } else {
            dx = 0.0
        }
    }

    let dy: CGFloat
    if actualSecondary.height > visibleFrame.height + tol {
        if actualSecondary.maxY > visibleFrame.maxY + tol {
            dy = visibleFrame.maxY - actualSecondary.maxY
        } else if actualSecondary.minY < visibleFrame.minY - tol {
            dy = visibleFrame.minY - actualSecondary.minY
        } else {
            dy = 0.0
        }
    } else {
        let effMY = min(safeMargin, (visibleFrame.height - actualSecondary.height) * 0.5)
        if actualSecondary.minY < visibleFrame.minY - tol {
            dy = (visibleFrame.minY + effMY) - actualSecondary.minY
        } else if actualSecondary.maxY > visibleFrame.maxY + tol {
            dy = (visibleFrame.maxY - effMY) - actualSecondary.maxY
        } else {
            dy = 0.0
        }
    }

    guard abs(dx) >= 2.0 || abs(dy) >= 2.0 else {
        return nil
    }

    // Independent movable dialogs and oversized standalone panels move directly without touching a parent.
    if kind != .sheet && secondaryPosSettable {
        let targetSec = CGRect(
            x: round(actualSecondary.minX + dx),
            y: round(actualSecondary.minY + dy),
            width: actualSecondary.width,
            height: actualSecondary.height
        )
        let changed = abs(targetSec.minX - actualSecondary.minX) >= 2.0
            || abs(targetSec.minY - actualSecondary.minY) >= 2.0
        return changed ? OPDSecondaryWindowAdjustment(targetSecondaryFrame: targetSec, targetParentFrame: nil) : nil
    }

    // Attached sheet (or non-movable dialog): shift owning parent window while keeping parent title bar
    // at or below `visibleFrame.maxY` and retaining a usable on-screen anchor.
    guard let parent, parentPosSettable, parent.width >= 40, parent.height >= 40 else {
        return nil
    }

    let newParentW = (parentSizeSettable && parent.width > visibleFrame.width && abs(dx) >= 2.0)
        ? round(visibleFrame.width)
        : parent.width
    let newParentH = parent.height

    var newParentX = (newParentW < parent.width && abs(newParentW - visibleFrame.width) <= 2.0)
        ? round(visibleFrame.minX)
        : round(parent.minX + dx)
    var newParentY = round(parent.minY + dy)

    if newParentY + newParentH > visibleFrame.maxY {
        newParentY = round(visibleFrame.maxY - newParentH)
    }

    let minVisibleOverlap = min(120.0, newParentW * 0.5)
    let minAllowedX = round(visibleFrame.minX - newParentW + minVisibleOverlap)
    let maxAllowedX = round(visibleFrame.maxX - minVisibleOverlap)
    newParentX = min(max(newParentX, minAllowedX), maxAllowedX)

    let candidateParent = CGRect(x: newParentX, y: newParentY, width: newParentW, height: newParentH)
    let parentChanged = abs(candidateParent.minX - parent.minX) >= 2.0
        || abs(candidateParent.minY - parent.minY) >= 2.0
        || abs(candidateParent.width - parent.width) >= 2.0
        || abs(candidateParent.height - parent.height) >= 2.0
    guard parentChanged else { return nil }
    return OPDSecondaryWindowAdjustment(targetSecondaryFrame: nil, targetParentFrame: candidateParent)
}

/// Combined single-step convenience helper (used by in-process AppKit sheets and unit tests):
/// computes resize target (Phase 1) plus predicted post-resize position fit (Phase 2).
public func opdComputeSecondaryWindowFit(
    secondary: CGRect,
    kind: OPDSecondaryWindowKind,
    secondarySizeSettable: Bool,
    secondaryPosSettable: Bool,
    parent: CGRect?,
    parentSizeSettable: Bool,
    parentPosSettable: Bool,
    visibleFrame: CGRect,
    margin: CGFloat = 8.0
) -> OPDSecondaryWindowAdjustment? {
    guard secondary.width >= 40, secondary.height >= 40,
          visibleFrame.width >= 200, visibleFrame.height >= 200 else {
        return nil
    }

    let tol: CGFloat = 2.0
    let fits = secondary.minX >= visibleFrame.minX - tol
        && secondary.maxX <= visibleFrame.maxX + tol
        && secondary.minY >= visibleFrame.minY - tol
        && secondary.maxY <= visibleFrame.maxY + tol
    if fits {
        return nil
    }

    let resizeTarget = opdComputeSecondaryResizeTarget(
        secondary: secondary,
        secondarySizeSettable: secondarySizeSettable,
        visibleFrame: visibleFrame,
        margin: margin
    )

    let predSec: CGRect
    if let sz = resizeTarget {
        if kind != .sheet && secondaryPosSettable {
            predSec = CGRect(x: secondary.minX, y: secondary.minY, width: sz.width, height: sz.height)
        } else {
            // Attached sheets stay horizontally centered on midX and anchored to top edge (maxY).
            predSec = CGRect(
                x: round(secondary.midX - sz.width * 0.5),
                y: round(secondary.maxY - sz.height),
                width: sz.width,
                height: sz.height
            )
        }
    } else {
        predSec = secondary
    }

    let posAdj = opdComputeSecondaryPositionFit(
        actualSecondary: predSec,
        kind: kind,
        secondaryPosSettable: secondaryPosSettable,
        parent: parent,
        parentSizeSettable: parentSizeSettable,
        parentPosSettable: parentPosSettable,
        visibleFrame: visibleFrame,
        margin: margin
    )

    let finalSec: CGRect?
    if let posSec = posAdj?.targetSecondaryFrame {
        finalSec = posSec
    } else if resizeTarget != nil {
        finalSec = predSec
    } else {
        finalSec = nil
    }

    let finalParent = posAdj?.targetParentFrame
    if finalSec == nil && finalParent == nil {
        return nil
    }
    return OPDSecondaryWindowAdjustment(
        targetSecondaryFrame: finalSec,
        targetParentFrame: finalParent
    )
}

/// Computes horizontal pan range and HUD capsule placement for an unshrinkable secondary window
/// whose width still exceeds `visibleFrame.width` after attempted resize (e.g. `1059 pt` `NSOpenPanel`
/// on `840 pt` portrait). Returns `nil` whenever the window fits within `visibleFrame.width` (±4 pt).
public func opdComputeSecondaryPanState(
    secondary: CGRect,
    visibleFrame: CGRect,
    hudSize: CGSize = CGSize(width: 272, height: 54),
    gap: CGFloat = 8.0
) -> OPDSecondaryPanState? {
    guard visibleFrame.width >= 200, visibleFrame.height >= 200,
          secondary.height >= 40,
          secondary.width > visibleFrame.width + 4.0 else {
        return nil
    }

    let leftAlignedX = visibleFrame.minX
    let rightAlignedX = visibleFrame.maxX - secondary.width
    let maxDeltaX = round(leftAlignedX - secondary.minX)
    let minDeltaX = round(rightAlignedX - secondary.minX)
    let span = max(1.0, leftAlignedX - rightAlignedX)
    let progress = min(max((leftAlignedX - secondary.minX) / span, 0.0), 1.0)
    let visibleFraction = min(max(visibleFrame.width / secondary.width, 0.1), 1.0)

    let hudX = round(min(
        max(visibleFrame.midX - hudSize.width * 0.5, visibleFrame.minX + 4.0),
        visibleFrame.maxX - hudSize.width - 4.0
    ))

    let aboveY = secondary.maxY + gap
    let belowY = secondary.minY - gap - hudSize.height
    let chosenY: CGFloat
    if aboveY + hudSize.height <= visibleFrame.maxY - 4.0 {
        chosenY = aboveY
    } else if belowY >= visibleFrame.minY + 4.0 {
        chosenY = belowY
    } else {
        chosenY = min(max(aboveY, visibleFrame.minY + 4.0), visibleFrame.maxY - hudSize.height - 4.0)
    }

    let hudFrame = CGRect(x: hudX, y: round(chosenY), width: hudSize.width, height: hudSize.height)
    return OPDSecondaryPanState(
        secondaryFrame: secondary,
        visibleFrame: visibleFrame,
        minDeltaX: minDeltaX,
        maxDeltaX: maxDeltaX,
        progress: progress,
        visibleFraction: visibleFraction,
        hudFrame: hudFrame
    )
}

/// Computes the clamped target AppKit origin for the movable window (either the parent window for
/// an attached `AXSheet`, or the panel itself for a standalone `NSOpenPanel`) given a requested
/// horizontal pan `deltaX`, ensuring the secondary window never pans past `[rightAlignedX, leftAlignedX]`.
public func opdComputePanTargetOrigin(
    currentMovableOrigin: CGPoint,
    currentSecondary: CGRect,
    requestedDeltaX: CGFloat,
    visibleFrame: CGRect
) -> CGPoint {
    guard currentSecondary.width > visibleFrame.width + 2.0 else {
        return currentMovableOrigin
    }
    let minDeltaX = (visibleFrame.maxX - currentSecondary.width) - currentSecondary.minX
    let maxDeltaX = visibleFrame.minX - currentSecondary.minX
    let clampedDelta = min(max(requestedDeltaX, minDeltaX), maxDeltaX)
    return CGPoint(x: round(currentMovableOrigin.x + clampedDelta), y: round(currentMovableOrigin.y))
}

/// Bounded per-window cooldown tracker for secondary windows whose `AXSize` shrink attempt was
/// clamped/rejected by AppKit `minSize` (e.g. `1059x266` `NSOpenPanel`). Prevents bursty
/// `AXFocusedWindowChanged` / `AXMainWindowChanged` notifications from repeatedly issuing futile
/// `AXSize` Mach IPC writes on the same window.
public struct OPDSecondaryResizeCooldown: Equatable, Sendable {
    private var rejectedAt: [UInt: Double] = [:]

    public init() {}

    public func shouldSkipResize(windowKey: UInt, now: Double, cooldown: Double = 2.0) -> Bool {
        guard windowKey != 0, let ts = rejectedAt[windowKey] else { return false }
        let dt = now - ts
        return dt >= 0.0 && dt < cooldown
    }

    public mutating func recordRejected(windowKey: UInt, now: Double, maxEntries: Int = 16) {
        guard windowKey != 0 else { return }
        if rejectedAt.count >= maxEntries && rejectedAt[windowKey] == nil {
            if let oldestKey = rejectedAt.min(by: { $0.value < $1.value })?.key {
                rejectedAt.removeValue(forKey: oldestKey)
            }
        }
        rejectedAt[windowKey] = now
    }

    public mutating func pruneExpired(now: Double, cooldown: Double = 2.0) {
        rejectedAt = rejectedAt.filter { _, ts in
            let dt = now - ts
            return dt >= 0.0 && dt < cooldown
        }
    }

    public mutating func reset() {
        rejectedAt.removeAll(keepingCapacity: false)
    }
}

// MARK: - Direct-touch full-screen pull

/// The AX API can return arbitrary CF objects. Swift cannot dynamically check
/// an AXUIElement cast, so validate the type ID before using the reference.
func opdWindowElement(_ value: CFTypeRef?) -> AXUIElement? {
    guard let value, CFGetTypeID(value) == AXUIElementGetTypeID() else { return nil }
    let element = value as! AXUIElement
    AXUIElementSetMessagingTimeout(element, 0.20)
    return element
}

func opdCanToggleFullScreen(desired: Bool, read: AXError, current: Bool?) -> Bool {
    switch read {
    case .success:
        return current == !desired
    case .attributeUnsupported, .notImplemented:
        // An explicit enter request may use the green button in older apps.
        return desired
    default:
        return false
    }
}

func opdWriteWindowFrame(enhancedUI: Bool, setEnhancedUI: (Bool) -> AXError,
                         resize: () -> AXError, move: () -> AXError) -> AXError {
    // A timed-out AX write can take effect. Restore based on the original value.
    defer {
        if enhancedUI { _ = setEnhancedUI(true) }
    }
    if enhancedUI { _ = setEnhancedUI(false) }
    let first = resize()
    guard first == .success else { return first }
    let position = move()
    guard position == .success else { return position }
    return resize()
}

func opdCanArrangeWindow(query: (CFString, inout DarwinBoolean) -> AXError) -> Bool {
    for attribute in [kAXSizeAttribute, kAXPositionAttribute] {
        var writable: DarwinBoolean = false
        guard query(attribute as CFString, &writable) == .success, writable.boolValue else { return false }
    }
    return true
}

func opdCompanionWindows<Window>(visible: [CGWindowID], owners: [CGWindowID: pid_t], maxCount: Int,
                                 load: (pid_t) -> [CGWindowID: Window], eligible: (Window) -> Bool) -> [Window] {
    var seen = Set<CGWindowID>()
    var byOwner: [pid_t: [CGWindowID: Window]] = [:]
    var result: [Window] = []
    for id in visible where seen.insert(id).inserted {
        guard result.count < maxCount else { break }
        guard let pid = owners[id] else { continue }
        if byOwner[pid] == nil { byOwner[pid] = load(pid) }
        if let window = byOwner[pid]?[id], eligible(window) { result.append(window) }
    }
    return result
}

/// Both the button and Control-Command-F toggle the current state. A successful
/// write can precede the Space transition, and a timeout can still mean delivery.
func opdFullScreenFallback(
    after write: AXError,
    canToggle: () -> Bool,
    pressButton: () -> AXError,
    sendShortcut: () -> Void
) {
    guard write == .attributeUnsupported || write == .notImplemented, canToggle() else { return }
    switch pressButton() {
    case .attributeUnsupported, .actionUnsupported, .noValue, .notImplemented:
        if canToggle() { sendShortcut() }
    default:
        return
    }
}

/// Operates in logical AppKit points. A system cancellation is passed to reset(),
/// never to the normal finger-lift path.
struct OPDWindowPull {
    // Finite animation tail for apps that do not send AX window notifications.
    static let transitionChecks: [TimeInterval] = [0.18, 0.55, 0.95]

    enum Event: Equatable {
        case progress(CGFloat, readyToExit: Bool)
        case showPanel
        case exitFullScreen
        case cancel
    }

    private var origins: [UInt8: CGPoint] = [:]
    private var lockedOut = false
    private var distance: CGFloat?
    private var cooldownUntil: TimeInterval = 0
    private let exitThreshold: CGFloat = 82

    var engaged: Bool { distance != nil }

    // Hiding the panel ends visual tracking, but fingers may still be down.
    mutating func dismissPanel() {
        origins.removeAll(keepingCapacity: true)
        distance = nil
    }

    mutating func reset() {
        dismissPanel()
        lockedOut = false
    }

    mutating func update(_ points: [OPDTouchPoint], now: TimeInterval) -> Event? {
        if points.count > 3 {
            let cancel = engaged
            reset()
            lockedOut = true
            return cancel ? .cancel : nil
        }
        if points.count < 3 {
            let finalDistance = distance
            let tracked = !origins.isEmpty || lockedOut
            reset()
            lockedOut = tracked && !points.isEmpty
            guard let finalDistance else { return nil }
            cooldownUntil = now + 0.45
            if finalDistance >= exitThreshold { return .exitFullScreen }
            return finalDistance >= 24 ? .showPanel : .cancel
        }
        guard !lockedOut, now >= cooldownUntil else { return nil }
        if origins.isEmpty {
            for point in points { origins[point.id] = point.position }
            return nil
        }

        var dx: CGFloat = 0
        var dy: CGFloat = 0
        var movingDown = 0
        for point in points {
            guard let start = origins[point.id] else {
                let cancel = engaged
                reset()
                lockedOut = true
                return cancel ? .cancel : nil
            }
            dx += point.position.x - start.x
            let delta = start.y - point.position.y
            dy += delta
            if delta >= 10 { movingDown += 1 }
        }
        dx /= 3
        dy /= 3
        if !engaged {
            guard dy >= 18, dy > abs(dx) * 1.2, movingDown >= 2 else {
                if abs(dx) >= 34 || dy <= -26 { lockedOut = true }
                return nil
            }
        }
        distance = max(0, dy)
        return .progress(max(0, dy), readyToExit: dy >= exitThreshold)
    }
}

// MARK: - Double-Tap Focused Input Detection

/// Detects double-taps from both native `clickCount >= 2` mouse events and touch-synthesized
/// rapid `clickCount == 1` leftMouseDown pairs (with finger jitter tolerance).
public struct OPDDoubleTapDetector {
    private var lastDownTime: Double = -1.0
    private var lastDownLocation: CGPoint = .zero

    public init() {}

    public mutating func reset() {
        lastDownTime = -1.0
        lastDownLocation = .zero
    }

    public mutating func recordMouseDown(
        timestamp: Double,
        location: CGPoint,
        clickCount: Int,
        maxInterval: Double = 0.45,
        maxDistance: CGFloat = 28.0
    ) -> Bool {
        if clickCount >= 2 {
            reset()
            return clickCount == 2
        }
        let dt = timestamp - lastDownTime
        let dist = hypot(location.x - lastDownLocation.x, location.y - lastDownLocation.y)
        if lastDownTime >= 0.0 && dt >= 0.02 && dt <= maxInterval && dist <= maxDistance {
            reset()
            return true
        }
        lastDownTime = timestamp
        lastDownLocation = location
        return false
    }
}

/// Checks whether a click point lies inside (or within `tolerance` of) the focused input element frame.
/// If the element reports an empty/unknown frame, returns `true` so custom inputs without AX geometry still work.
public func opdPointMatchesFocusedInput(
    clickPoint: CGPoint,
    focusedFrame: CGRect,
    tolerance: CGFloat = 16.0
) -> Bool {
    if focusedFrame.isNull || focusedFrame.isEmpty || focusedFrame.width <= 1.0 || focusedFrame.height <= 1.0 {
        return true
    }
    return focusedFrame.insetBy(dx: -tolerance, dy: -tolerance).contains(clickPoint)
}

// MARK: - Multi-Display Built-in Selection & External Orientation Alignment

public struct OPDDisplayDescriptor: Equatable, Sendable {
    public let id: UInt32
    public let isBuiltin: Bool
    public let isMain: Bool
    public let isInMirrorSet: Bool
    public let rotationDeg: Int
    public let nativeWidth: Int
    public let nativeHeight: Int
    public let frame: CGRect
    public let visibleFrame: CGRect

    public init(
        id: UInt32,
        isBuiltin: Bool,
        isMain: Bool,
        isInMirrorSet: Bool,
        rotationDeg: Int,
        nativeWidth: Int,
        nativeHeight: Int,
        frame: CGRect,
        visibleFrame: CGRect
    ) {
        self.id = id
        self.isBuiltin = isBuiltin
        self.isMain = isMain
        self.isInMirrorSet = isInMirrorSet
        self.rotationDeg = rotationDeg
        self.nativeWidth = nativeWidth
        self.nativeHeight = nativeHeight
        self.frame = frame
        self.visibleFrame = visibleFrame
    }
}

/// Selects the built-in OPD2515 tablet display even when an external USB-C DP/HDMI monitor
/// becomes the macOS Main Display (`Origin=(0,0)`) or Mirror Master.
public func opdSelectBuiltinDisplay(_ displays: [OPDDisplayDescriptor]) -> OPDDisplayDescriptor? {
    let matchesOpdPanel: (OPDDisplayDescriptor) -> Bool = {
        ($0.nativeWidth == 1680 && $0.nativeHeight == 2520) ||
        ($0.nativeWidth == 2520 && $0.nativeHeight == 1680)
    }
    if let exact = displays.first(where: { $0.isBuiltin && matchesOpdPanel($0) }) {
        return exact
    }
    if let geom = displays.first(where: matchesOpdPanel) {
        return geom
    }
    if let builtin = displays.first(where: { $0.isBuiltin }) {
        return builtin
    }
    if let main = displays.first(where: { $0.isMain }) {
        return main
    }
    return displays.first
}

/// Returns `true` only if `windowFrameAppKit` lives primarily on the built-in tablet screen.
/// Prevents `OPDRotationWindowAdapter` from resizing/clamping windows open on an external monitor
/// when the tablet rotates.
public func opdShouldAdaptWindowOnBuiltinRotation(
    windowFrameAppKit: CGRect,
    builtinScreenFrame: CGRect
) -> Bool {
    guard !windowFrameAppKit.isEmpty, !builtinScreenFrame.isEmpty else { return false }
    let center = CGPoint(x: windowFrameAppKit.midX, y: windowFrameAppKit.midY)
    if builtinScreenFrame.contains(center) { return true }
    let inter = windowFrameAppKit.intersection(builtinScreenFrame)
    guard !inter.isNull, !inter.isEmpty else { return false }
    let winArea = windowFrameAppKit.width * windowFrameAppKit.height
    let interArea = inter.width * inter.height
    return winArea > 0 && (interArea / winArea) >= 0.5
}

/// Computes whether an external display needs its WindowServer rotation restored after a
/// built-in tablet rotation (or mirror-mode hot-plug). Returns `nil` when no change is needed.
public func opdExternalAlignedRotation(
    tabletRotationDeg: Int,
    ext: OPDDisplayDescriptor,
    extPrevDeg: Int
) -> Int? {
    guard !ext.isBuiltin else { return nil }
    let cur = opdNormalizeRotationDeg(ext.rotationDeg)
    let prev = opdNormalizeRotationDeg(extPrevDeg)
    let tab = opdNormalizeRotationDeg(tabletRotationDeg)
    if cur != prev {
        return prev
    }
    if ext.isInMirrorSet && ext.nativeWidth > ext.nativeHeight && cur != 0 && cur == tab {
        return 0
    }
    return nil
}

// MARK: - Touch selection policy

enum OPDPointerSource {
    case unknown, touch, pointer
}

enum OPDSelectionMode: String, CaseIterable {
    case off, automatic, always

    func enablesSelection(source: OPDPointerSource, directTouch: Bool) -> Bool {
        self == .always || (self == .automatic && directTouch && source == .touch)
    }

    static func isScreenDriver(vendor: Int, product: Int, name: String) -> Bool {
        // Both the absolute pointer and the virtual trackpad identify as regular mice.
        (vendor == 0x27c6 && [0x9966, 0x9967, 0x9968, 0x996a].contains(product))
            || name.hasPrefix("OPD2515 GT9966")
    }
}

enum OPDSelectionCheck {
    static func observedWindow<Window>(_ window: Window?, register: (Window) -> Bool) -> Window? {
        guard let window, register(window) else { return nil }
        return window
    }

    enum EmptyResult: Equatable { case paste, retry(TimeInterval), hideOnly }

    // An empty inspection may precede an Electron or PDF host's late selection.
    static func emptyResult(canShowPaste: Bool, retryDelay: TimeInterval?) -> EmptyResult {
        if canShowPaste { return .paste }
        if let retryDelay { return .retry(retryDelay) }
        return .hideOnly
    }

    static func toolbarFrame(_ frame: CGRect, avoiding keyboard: CGRect?, visible: CGRect) -> CGRect {
        guard let keyboard, frame.intersects(keyboard) else { return frame }
        let gap: CGFloat = 8
        let candidates = [
            frame.offsetBy(dx: keyboard.maxX + gap - frame.minX, dy: 0),
            frame.offsetBy(dx: keyboard.minX - gap - frame.maxX, dy: 0),
            frame.offsetBy(dx: 0, dy: keyboard.maxY + gap - frame.minY),
            frame.offsetBy(dx: 0, dy: keyboard.minY - gap - frame.maxY)
        ]
        func distance(_ rect: CGRect) -> CGFloat {
            abs(frame.minX - rect.minX) + abs(frame.minY - rect.minY)
        }
        let bounds = visible.insetBy(dx: gap, dy: gap)
        return candidates.filter { bounds.contains($0) }.min { distance($0) < distance($1) } ?? frame
    }

    static func preferredSelection<Element, Selection>(in elements: ArraySlice<Element>,
                                                        read: (Element) -> Selection?,
                                                        hasText: (Selection) -> Bool) -> Selection? {
        var rangeOnly: Selection?
        for element in elements {
            guard let result = read(element) else { continue }
            if hasText(result) { return result }
            if rangeOnly == nil { rangeOnly = result }
        }
        return rangeOnly
    }

    enum PollAction { case keep, dismiss, inspect, inspectMenu }

    static func pollAction<Identity: Equatable>(selection: Identity?, previous: Identity?,
                                               presented: Identity?, focusChanged: Bool,
                                               previousCopy: Bool?, copy: Bool?) -> PollAction {
        if let selection {
            if selection == presented { return .keep }
            return selection != previous || presented != nil ? .inspect : .keep
        }
        if focusChanged { return .dismiss }
        if previousCopy == false && copy == true { return .inspectMenu }
        if presented != nil || previous != nil || (previousCopy == true && copy == false) { return .dismiss }
        return .keep
    }

    /// The fast poll reads only the focused element and web area. A selection confirmed
    /// through a hit or ancestor element is invisible to it, so an older poll selection must
    /// not later read as the user clearing the selection that was just presented. The Copy
    /// menu state is independent of that identity and stays comparable, preferring the state
    /// the inspection just read.
    static func pollBaseline<Identity>(presenting identity: Identity?, observable: Bool, previous: Identity?,
                                       previousCopy: Bool?, inspectedCopy: Bool?)
        -> (presented: Identity?, previous: Identity?, copy: Bool?) {
        guard let identity, observable else { return (nil, nil, inspectedCopy ?? previousCopy) }
        return (identity, previous, previousCopy)
    }

    enum WindowRead: Equatable {
        case ready, retry(TimeInterval), dismiss
    }

    static func windowRead(available: Bool, retryDelay: TimeInterval?) -> WindowRead {
        if available { return .ready }
        if let retryDelay { return .retry(retryDelay) }
        return .dismiss
    }

    static func validWindow<Window: Equatable>(_ window: Window?, fieldOwner: Window?) -> Window? {
        guard let window, fieldOwner == nil || fieldOwner == window else { return nil }
        return window
    }

    static func searchURL(text: String, locale: Locale) -> URL? {
        let query = text.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !query.isEmpty else { return nil }
        let useBaidu = locale.region?.identifier == "CN" ||
            (locale.region == nil && locale.language.script?.identifier == "Hans")
        var components = URLComponents()
        components.scheme = "https"
        components.host = useBaidu ? "www.baidu.com" : "www.bing.com"
        components.path = useBaidu ? "/s" : "/search"
        components.queryItems = [URLQueryItem(name: useBaidu ? "wd" : "q", value: String(query.prefix(240)))]
        // Both endpoints use form decoding, where an unescaped plus would become a space.
        components.percentEncodedQuery = components.percentEncodedQuery?.replacingOccurrences(of: "+", with: "%2B")
        return components.url
    }

    static func confirmsEmpty(_ length: Int?) -> Bool {
        length == 0
    }

    static func allowsPasteOnLift(rapidTap: Bool, scrolled: Bool, distance: CGFloat) -> Bool {
        rapidTap && !scrolled && distance < 8
    }

    static func canStartDrag(anchor: CGPoint?, ownsPress: (CGPoint) -> Bool) -> Bool {
        guard let anchor else { return false }
        return ownsPress(anchor)
    }

    static func acceptsDragHit<Node: Equatable>(pid: pid_t, hitPid: pid_t, window: Node, hitWindow: Node?,
                                                owner: Node, hit: Node, role: (Node) -> String?,
                                                parent: (Node) -> Node?) -> Bool {
        guard pid == hitPid, hitWindow == window else { return false }
        var node = hit
        for _ in 0..<16 {
            if node == owner { return true }
            // PDFKit groups text under AXPage. Never cross an interactive control.
            switch role(node) {
            case "AXStaticText", "AXGroup", "AXParagraph", "AXHeading", "AXCell", "AXRow", "AXTable", "AXPage":
                guard let next = parent(node) else { return false }
                node = next
            default:
                return false
            }
        }
        return node == owner
    }

    static func mayWrite(_ operation: Operation, secure: Bool) -> Bool {
        !operation.isCancelled && !secure
    }

    static func acceptsAction<Focus: Equatable>(original: Focus, current: Focus, protected: Bool) -> Bool {
        !protected && original == current
    }

    // A selection may change during the last few scroll events. Read it once
    // the viewport has settled, even when the host sends no further notification.
    static func delay(_ requested: TimeInterval, now: TimeInterval, suppressedUntil: TimeInterval) -> TimeInterval {
        max(requested, suppressedUntil - now)
    }

    static func needsReadOnLift(distance: CGFloat, duration: TimeInterval, rapidTap: Bool, scrolled: Bool) -> Bool {
        !scrolled && (distance >= 8 || rapidTap || duration >= 0.35)
    }
}

/// A single comparison can become due while the AX queue is still reading.
struct OPDDeferredComparison {
    private var due = false

    mutating func request() { due = true }
    mutating func cancel() { due = false }

    mutating func takeIfIdle(inspecting: Bool, scheduled: Bool, comparing: Bool) -> Bool {
        guard due, !inspecting, !scheduled, !comparing else { return false }
        due = false
        return true
    }
}

/// A cancelled read cannot consume the first poll after switching from a mouse.
struct OPDSelectionBaseline {
    enum Decision { case ignore, record, compare, dismiss }
    private(set) var pending = false

    mutating func start(skipExisting: Bool) {
        pending = skipExisting
    }

    mutating func acceptPoll(isCurrent: Bool, windowAvailable: Bool, checkScheduled: Bool) -> Decision {
        // A transient AX failure must not replace the last focus or cancel a lift retry.
        guard isCurrent else { return .ignore }
        guard windowAvailable else { return checkScheduled ? .ignore : .dismiss }
        if pending {
            pending = false
            return .record
        }
        return checkScheduled ? .ignore : .compare
    }
}

// MARK: - Menu Bar Telemetry Formatting

/// Formats the compact menu-bar telemetry string using chassis shell temperature
/// (never die temperature). Falls back to power-only when shell temperature is unavailable.
public func opdFormatMenuBarMetricsTitle(
    showMenuBarMetrics: Bool,
    kernelAvailable: Bool,
    powerMw: Int32,
    shellTempValid: Bool,
    shellTempC: Double
) -> String {
    guard showMenuBarMetrics, kernelAvailable else { return "" }
    let w = abs(Double(powerMw)) / 1000.0
    if shellTempValid && shellTempC.isFinite && shellTempC >= 5.0 && shellTempC <= 95.0 {
        return String(format: "%.1fW · %.0f°C", w, shellTempC)
    }
    return String(format: "%.1fW", w)
}
