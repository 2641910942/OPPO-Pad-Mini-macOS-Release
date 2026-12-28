// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import OSLog
import Carbon.HIToolbox

let OPDTouchLog = Logger(subsystem: OPDTouchConstants.bundleID, category: "TouchEnhancements")

enum OPDTouchConstants {
    static let syntheticEventTag = Int64(0x4F504453) // OPDS
    static let bundleID = Bundle.main.bundleIdentifier ?? "org.unixnu.OPDTouchControl"
}

/// Captured on the main thread before AX reads run on a worker queue.
struct DisplayGeometry {
    let frames = NSScreen.screens.map(\.frame)
    var primaryHeight: CGFloat { frames.first?.height ?? 0 }

    func visibleRect(_ quartzRect: CGRect) -> NSRect? {
        var rect = opdQuartzToAppKitRect(quartzRect, primaryScreenMaxY: primaryHeight)
        rect.size.width = max(rect.width, 1)
        let center = NSPoint(x: rect.midX, y: rect.midY)
        return frames.contains { $0.insetBy(dx: -8, dy: -8).contains(center) } ? rect : nil
    }
}

enum CoordHelper {
    /// Primary display height used to convert between Cocoa (bottom-left) and Quartz (top-left) Y coordinates.
    static var primaryScreenHeight: CGFloat {
        NSScreen.screens.first?.frame.height ?? 0
    }

    static func quartzToCocoa(_ pt: CGPoint) -> NSPoint {
        NSPoint(x: pt.x, y: primaryScreenHeight - pt.y)
    }

    static func cocoaToQuartz(_ pt: NSPoint) -> CGPoint {
        CGPoint(x: pt.x, y: primaryScreenHeight - pt.y)
    }

    static func screenContaining(cocoaPoint pt: NSPoint) -> NSScreen? {
        opdScreen(at: pt, screens: NSScreen.screens, main: NSScreen.main, frame: { $0.frame })
    }
}

enum KeySender {
    /// Returns modifier flags for any genuinely pressed hardware keyboard keys (empty when using touch only).
    private static func physicalModifierFlags() -> CGEventFlags {
        var held: CGEventFlags = []
        if CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_Command)) ||
           CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_RightCommand)) {
            held.insert(.maskCommand)
        }
        if CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_Control)) ||
           CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_RightControl)) {
            held.insert(.maskControl)
        }
        if CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_Shift)) ||
           CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_RightShift)) {
            held.insert(.maskShift)
        }
        if CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_Option)) ||
           CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_RightOption)) {
            held.insert(.maskAlternate)
        }
        return held
    }

    static func sendKey(_ keyCode: CGKeyCode, flags: CGEventFlags, targetPid: pid_t) {
        guard !IsSecureEventInputEnabled(), NSWorkspace.shared.frontmostApplication?.processIdentifier == targetPid else { return }
        func post(_ event: CGEvent) {
            event.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
            event.postToPid(targetPid)
        }

        guard let source = CGEventSource(stateID: .privateState) else { return }
        guard let down = CGEvent(keyboardEventSource: source, virtualKey: keyCode, keyDown: true),
              let up = CGEvent(keyboardEventSource: source, virtualKey: keyCode, keyDown: false) else {
            return
        }
        down.flags = flags
        up.flags = flags
        post(down)
        post(up)

        if !flags.isEmpty, let clear = CGEvent(source: source) {
            clear.type = .flagsChanged
            clear.flags = physicalModifierFlags()
            post(clear)
        }
    }
}
