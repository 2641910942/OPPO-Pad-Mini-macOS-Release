// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox

/// One HID callback per bridge. Each overlay owns its own preferences and lifetime.
@MainActor
protocol OPDTouchConsumer: AnyObject {
    var requested: Bool { get }
    var needsPointerAccess: Bool { get }
    var settingsChanged: (() -> Void)? { get set }
    func update(available: Bool, directTouch: Bool, trusted: Bool)
    func receive(_ points: [OPDTouchPoint], in frame: CGRect)
    func cancelTouches()
}

@MainActor
final class OPDTouchSession: NSObject {
    private let bridge: OPDTouchBridge
    private var consumers: [OPDTouchConsumer] = []
    private var started = false
    private var directTouch = false
    private var protected = true
    private var trusted = false
    private var listenAccess = false
    private var waitForLift = false
    private var touching = false

    init(bridge: OPDTouchBridge) {
        self.bridge = bridge
        super.init()
    }

    func register(_ consumer: OPDTouchConsumer) {
        guard !consumers.contains(where: { $0 === consumer }) else { return }
        consumers.append(consumer)
        consumer.settingsChanged = { [weak self] in self?.reconcile() }
    }

    func start() {
        guard !started else { return }
        started = true
        directTouch = bridge.mode == 1
        NotificationCenter.default.addObserver(self, selector: #selector(screenChanged),
            name: NSApplication.didChangeScreenParametersNotification, object: nil)
        let session = OPDSessionLockSnapshot.fromCGSessionDictionary(CGSessionCopyCurrentDictionary() as? [String: Any])
        protected = IsSecureEventInputEnabled() || session != .valid(onConsole: true, screenIsLocked: false)
        reconcile()
    }

    func stop() {
        guard started else { return }
        started = false
        reconcile()
        NotificationCenter.default.removeObserver(self)
    }

    func syncMode() {
        guard started, directTouch != (bridge.mode == 1) else { return }
        directTouch = bridge.mode == 1
        screenChanged()
    }

    func updateProtection(_ value: Bool) {
        guard started else { return }
        let changed = value != protected
        protected = value
        guard consumers.contains(where: { $0.requested }) else { return }
        guard changed || AXIsProcessTrusted() != trusted || pointerAccess != listenAccess else { return }
        reconcile()
    }

    private var pointerAccess: Bool {
        directTouch && consumers.contains(where: { $0.needsPointerAccess }) && CGPreflightListenEventAccess()
    }

    @objc private func screenChanged() {
        if touching { waitForLift = true }
        for consumer in consumers where consumer.requested { consumer.cancelTouches() }
        reconcile()
    }

    private func reconcile() {
        trusted = AXIsProcessTrusted()
        listenAccess = pointerAccess
        let screen = opdBuiltinNSScreen(displayID: bridge.builtinDisplayID)
        let available = started && !protected && trusted && screen?.frame.isEmpty == false
        for consumer in consumers {
            consumer.update(available: available, directTouch: directTouch, trusted: trusted)
        }
        guard available, directTouch, let frame = screen?.frame, !frame.isEmpty,
              consumers.contains(where: { $0.requested }) else {
            bridge.onDirectTouchFrame = nil
            touching = false
            waitForLift = false
            return
        }
        bridge.onDirectTouchFrame = { [weak self] contacts, count, cancelled in
            guard let self else { return }
            self.touching = count > 0
            if cancelled || self.waitForLift || IsSecureEventInputEnabled() {
                if !self.waitForLift {
                    for consumer in self.consumers where consumer.requested { consumer.cancelTouches() }
                }
                self.waitForLift = count > 0
                return
            }
            let points = UnsafeBufferPointer(start: contacts, count: Int(count)).map { contact in
                OPDTouchPoint(id: contact.contactID, position: CGPoint(
                    x: frame.minX + contact.x * frame.width, y: frame.maxY - contact.y * frame.height))
            }
            for consumer in self.consumers where consumer.requested { consumer.receive(points, in: frame) }
        }
    }

    static func requestAccessibility() {
        let options = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
        _ = AXIsProcessTrustedWithOptions(options)
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
    }
}
