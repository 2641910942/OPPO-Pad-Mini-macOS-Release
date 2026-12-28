// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import QuartzCore
import Carbon.HIToolbox

// MARK: - Non-Activating Floating Panel (Instant Pass-Through Dismiss on Scroll/Gesture)

final class OPDTouchOverlayPanel: NSPanel {
    var onScrollOrGestureInterrupt: (() -> Void)?

    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }

    init(contentRect: NSRect) {
        super.init(
            contentRect: contentRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        self.isFloatingPanel = true
        self.level = .floating
        self.hidesOnDeactivate = false
        self.isOpaque = false
        self.backgroundColor = .clear
        self.hasShadow = true
        self.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient]
        self.ignoresMouseEvents = false
    }

    override func sendEvent(_ event: NSEvent) {
        switch event.type {
        case .scrollWheel, .beginGesture, .magnify, .smartMagnify, .rotate:
            onScrollOrGestureInterrupt?()
            return
        case .directTouch:
            if event.touches(matching: .touching, in: nil).count >= 2 {
                onScrollOrGestureInterrupt?()
                return
            }
        default:
            break
        }
        super.sendEvent(event)
    }

    override func scrollWheel(with event: NSEvent) {
        onScrollOrGestureInterrupt?()
    }
}

extension NSVisualEffectView {
    func applyRoundedMask(radius r: CGFloat) {
        // The behind-window blur needs the same silhouette as the content layer.
        wantsLayer = true
        layer?.cornerRadius = r
        layer?.masksToBounds = true
        let edge = ceil(r * 2 + 2)
        let size = NSSize(width: edge, height: edge)
        let img = NSImage(size: size, flipped: false) { rect in
            NSColor.clear.setFill()
            rect.fill()
            NSColor.black.setFill()
            NSBezierPath(roundedRect: rect, xRadius: r, yRadius: r).fill()
            return true
        }
        img.capInsets = NSEdgeInsets(top: r, left: r, bottom: r, right: r)
        img.resizingMode = .stretch
        maskImage = img
    }
}

// MARK: - Touch-Safe Interactive Control

class OPDOverlayButton: NSView {
    var onTap: (() -> Void)?
    var onMultiTouchCancel: (() -> Void)?

    var isPressed = false {
        didSet {
            if oldValue != isPressed { needsDisplay = true }
        }
    }
    private var lastDirectTouchTime: TimeInterval = 0
    private var activeTouchIdentity: (any NSObjectProtocol & NSCopying)?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        self.allowedTouchTypes = [.direct]
        self.wantsLayer = true
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func touchesBegan(with event: NSEvent) {
        if event.touches(matching: .touching, in: nil).count >= 2 {
            activeTouchIdentity = nil
            isPressed = false
            onMultiTouchCancel?()
            return
        }
        guard let t = event.touches(matching: .began, in: self).first else { return }
        guard bounds.contains(t.location(in: self)) else { return }
        lastDirectTouchTime = ProcessInfo.processInfo.systemUptime
        activeTouchIdentity = t.identity
        isPressed = true
    }

    override func touchesMoved(with event: NSEvent) {
        if event.touches(matching: .touching, in: nil).count >= 2 {
            activeTouchIdentity = nil
            isPressed = false
            onMultiTouchCancel?()
            return
        }
        guard let id = activeTouchIdentity,
              let t = event.touches(matching: .moved, in: self).first(where: { $0.identity.isEqual(id) }) else { return }
        isPressed = bounds.insetBy(dx: -12, dy: -12).contains(t.location(in: self))
    }

    override func touchesEnded(with event: NSEvent) {
        guard let id = activeTouchIdentity,
              let t = event.touches(matching: .ended, in: self).first(where: { $0.identity.isEqual(id) }) else { return }
        let inside = bounds.insetBy(dx: -12, dy: -12).contains(t.location(in: self))
        activeTouchIdentity = nil
        isPressed = false
        lastDirectTouchTime = ProcessInfo.processInfo.systemUptime
        if inside {
            onTap?()
        }
    }

    override func touchesCancelled(with event: NSEvent) {
        activeTouchIdentity = nil
        isPressed = false
    }

    override func mouseDown(with event: NSEvent) {
        if ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 { return }
        isPressed = true
    }

    override func mouseDragged(with event: NSEvent) {
        if ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 { return }
        let pt = convert(event.locationInWindow, from: nil)
        isPressed = bounds.insetBy(dx: -12, dy: -12).contains(pt)
    }

    override func mouseUp(with event: NSEvent) {
        if ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 {
            isPressed = false
            return
        }
        let pt = convert(event.locationInWindow, from: nil)
        let inside = bounds.insetBy(dx: -12, dy: -12).contains(pt)
        isPressed = false
        if inside {
            onTap?()
        }
    }
}
