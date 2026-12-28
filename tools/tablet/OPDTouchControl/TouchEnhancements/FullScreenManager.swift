// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import Carbon.HIToolbox
import ApplicationServices

// MARK: - Full-Screen State & Window Placement

enum WindowPlacement: String {
    case exitOnly
    case enterFullScreen
    case leftHalf
    case rightHalf
    case topHalf
    case bottomHalf
    case fill
    case arrangeLeftRight
    case arrangeLeftRightQuarters
    case arrangeQuarters
    case centered
}

struct FullScreenSnapshot: Equatable {
    let isFullScreen: Bool
    let isNativeAXFullScreen: Bool
    let targetPid: pid_t
    let bundleID: String
    let screenFrame: NSRect

    static let none = FullScreenSnapshot(
        isFullScreen: false,
        isNativeAXFullScreen: false,
        targetPid: 0,
        bundleID: "",
        screenFrame: .zero
    )
}

// MARK: - Full-Screen State Inspector & Window Layout Controller

final class FullScreenManager {
    private var windowObserver: AXObserver?
    private var observedPid: pid_t?
    private var refreshPending = false
    private var pendingResize: DispatchWorkItem?
    private let inspectionQueue = DispatchQueue(label: "org.unixnu.OPDTouchControl.fullscreen", qos: .utility)
    private var inspectionGeneration = 0
    private var inspectionInFlight = false
    private var workspaceObservers: [NSObjectProtocol] = []
    private var pendingRechecks: [DispatchWorkItem] = []
    private var layoutRetryWork: DispatchWorkItem?

    private(set) var currentState: FullScreenSnapshot = .none
    var isEnabled = false {
        didSet {
            guard oldValue != isEnabled else { return }
            if isEnabled {
                start()
            } else {
                stop()
            }
        }
    }

    var onStateChanged: ((FullScreenSnapshot) -> Void)?

    private static let ignoredBundleIDs: Set<String> = [
        OPDTouchConstants.bundleID,
        "com.apple.SecurityAgent",
        "com.apple.dock",
        "com.apple.controlcenter",
        "com.apple.notificationcenterui",
        "com.apple.Spotlight",
        "com.apple.loginwindow",
        "com.apple.ScreenSaver.Engine",
        "com.apple.WindowManager"
    ]

    func start() {
        stop()
        guard isEnabled else { return }

        let wsNC = NSWorkspace.shared.notificationCenter
        let spaceObs = wsNC.addObserver(
            forName: NSWorkspace.activeSpaceDidChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.scheduleBurstRefresh()
        }
        let appObs = wsNC.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.cancelPendingActions()
            self?.scheduleBurstRefresh()
        }
        let unhideObs = wsNC.addObserver(
            forName: NSWorkspace.didUnhideApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.scheduleBurstRefresh()
        }
        workspaceObservers = [spaceObs, appObs, unhideObs]

        refreshState()
        OPDTouchLog.debug("FullScreenManager started")
    }

    func stop() {
        inspectionGeneration += 1
        inspectionInFlight = false
        observeWindows(of: nil)
        refreshPending = false
        cancelPendingRechecks()
        cancelPendingActions()

        let wsNC = NSWorkspace.shared.notificationCenter
        for obs in workspaceObservers {
            wsNC.removeObserver(obs)
        }
        workspaceObservers.removeAll()

        if currentState != .none {
            currentState = .none
            onStateChanged?(.none)
        }
    }

    func refreshNow() {
        guard isEnabled else { return }
        refreshState()
    }

    // Borderless video and in-place transitions need not change Spaces.
    private func observeWindows(of pid: pid_t?) {
        guard observedPid != pid else { return }
        pendingResize?.cancel()
        pendingResize = nil
        if let observer = windowObserver {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
        }
        windowObserver = nil
        observedPid = nil
        guard let pid else { return }
        var result: AXObserver?
        let error = AXObserverCreate(pid, { observer, _, _, context in
            guard let context else { return }
            let owner = Unmanaged<FullScreenManager>.fromOpaque(context).takeUnretainedValue()
            guard owner.windowObserver === observer else { return }
            owner.scheduleWindowRefresh()
        }, &result)
        guard error == .success, let observer = result else { return }
        let app = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(app, 0.10)
        let context = Unmanaged.passUnretained(self).toOpaque()
        for name in [kAXFocusedWindowChangedNotification, kAXWindowCreatedNotification,
                     kAXWindowResizedNotification, kAXWindowMovedNotification,
                     kAXWindowMiniaturizedNotification, kAXWindowDeminiaturizedNotification] {
            AXObserverAddNotification(observer, app, name as CFString, context)
        }
        windowObserver = observer
        observedPid = pid
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
    }

    private func scheduleWindowRefresh() {
        pendingResize?.cancel()
        let settled = DispatchWorkItem { [weak self] in self?.refreshState() }
        pendingResize = settled
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.12, execute: settled)
    }

    private func cancelPendingRechecks() {
        for item in pendingRechecks {
            item.cancel()
        }
        pendingRechecks.removeAll()
    }

    private func scheduleBurstRefresh() {
        cancelPendingRechecks()
        refreshState()
        for delay in OPDWindowPull.transitionChecks {
            let item = DispatchWorkItem { [weak self] in
                self?.refreshState()
            }
            pendingRechecks.append(item)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: item)
        }
    }

    private func refreshState() {
        guard isEnabled else { return }
        guard !IsSecureEventInputEnabled(), AXIsProcessTrusted(),
              let front = NSWorkspace.shared.frontmostApplication,
              !Self.ignoredBundleIDs.contains(front.bundleIdentifier ?? "") else {
            observeWindows(of: nil)
            publish(.none)
            return
        }
        let pid = front.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        if currentState.targetPid != pid { publish(.none) }
        observeWindows(of: pid)
        guard !inspectionInFlight else {
            refreshPending = true
            return
        }
        inspectionInFlight = true
        let generation = inspectionGeneration
        let displays = DisplayGeometry()
        let mainFrame = NSScreen.main?.frame ?? displays.frames.first
        inspectionQueue.async { [weak self] in
            guard let self else { return }
            let result = self.inspect(pid: pid, bundleID: bundleID, displays: displays, mainFrame: mainFrame)
            DispatchQueue.main.async {
                guard generation == self.inspectionGeneration else { return }
                self.inspectionInFlight = false
                if self.refreshPending {
                    self.refreshPending = false
                    self.refreshState()
                    return
                }
                guard self.isEnabled,
                      NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { return }
                self.publish(result)
            }
        }
    }

    private func publish(_ next: FullScreenSnapshot) {
        if next != currentState {
            currentState = next
            OPDTouchLog.debug("FullScreen state changed: isFS=\(next.isFullScreen) native=\(next.isNativeAXFullScreen) app=\(next.bundleID)")
            onStateChanged?(next)
        }
    }

    // MARK: - Inspection

    private func inspect(pid: pid_t, bundleID: String, displays: DisplayGeometry, mainFrame: NSRect?) -> FullScreenSnapshot {
        guard let win = primaryWindow(of: applicationElement(for: pid)) else { return .none }
        let native = readBoolAttribute(win, attribute: "AXFullScreen") == true
        let rect = readWindowQuartzRect(win)
        let frame: NSRect?
        if let rect {
            let center = NSPoint(x: rect.midX, y: displays.primaryHeight - rect.midY)
            frame = displays.frames.first { $0.contains(center) }
        } else {
            frame = mainFrame
        }
        guard let frame else { return .none }
        if !native {
            guard bundleID != "com.apple.finder", let rect,
                  isBorderlessFullScreen(window: win, quartzRect: rect, frame: frame,
                                         primaryHeight: displays.primaryHeight) else { return .none }
        }
        return FullScreenSnapshot(isFullScreen: true, isNativeAXFullScreen: native, targetPid: pid,
                                  bundleID: bundleID, screenFrame: frame)
    }

    private func isBorderlessFullScreen(window: AXUIElement, quartzRect: CGRect, frame: NSRect, primaryHeight: CGFloat) -> Bool {
        let screenQuartzLeft = frame.minX
        let screenQuartzTop = primaryHeight - frame.maxY

        let coversFullFrame =
            abs(quartzRect.origin.x - screenQuartzLeft) <= 2.0 &&
            abs(quartzRect.origin.y - screenQuartzTop) <= 2.0 &&
            quartzRect.width >= frame.width - 2.0 &&
            quartzRect.height >= frame.height - 2.0

        guard coversFullFrame else { return false }

        if let subrole = readStringAttribute(window, attribute: kAXSubroleAttribute),
           subrole == "AXDesktop" || subrole == "AXSystemDialog" || subrole == "AXFloatingWindow" {
            return false
        }

        // Avoid false positives on ordinary maximized windows when user hides menu bar + Dock
        var minBtn: CFTypeRef?
        let hasMinimizeBtn = AXUIElementCopyAttributeValue(window, kAXMinimizeButtonAttribute as CFString, &minBtn) == .success && minBtn != nil
        var zoomBtn: CFTypeRef?
        let hasZoomBtn = AXUIElementCopyAttributeValue(window, kAXZoomButtonAttribute as CFString, &zoomBtn) == .success && zoomBtn != nil
        return !(hasMinimizeBtn && hasZoomBtn)
    }

    // MARK: - Actions (Exit Full Screen & Tile)

    private func cancelPendingActions() {
        layoutRetryWork?.cancel()
        layoutRetryWork = nil
    }

    private func isCurrentWindow(_ window: AXUIElement, pid: pid_t) -> Bool {
        guard isEnabled, !IsSecureEventInputEnabled(), NSWorkspace.shared.frontmostApplication?.processIdentifier == pid,
              let focused = primaryWindow(of: applicationElement(for: pid)) else { return false }
        return CFEqual(window, focused)
    }

    func perform(placement: WindowPlacement, preferredPid: pid_t, preferredScreenFrame: NSRect?) {
        cancelPendingActions()
        guard isEnabled, !IsSecureEventInputEnabled(), AXIsProcessTrusted(),
              let front = NSWorkspace.shared.frontmostApplication,
              !Self.ignoredBundleIDs.contains(front.bundleIdentifier ?? "") else { return }
        let targetPid = front.processIdentifier
        guard preferredPid == targetPid else { return }

        let appElem = applicationElement(for: targetPid)
        guard let win = primaryWindow(of: appElem) else {
            scheduleBurstRefresh()
            return
        }

        let isNativeFS = readBoolAttribute(win, attribute: "AXFullScreen") == true
        let winRect = readWindowQuartzRect(win)
        guard let targetScreen: NSScreen = {
            if let sf = preferredScreenFrame,
               let matched = NSScreen.screens.first(where: { $0.frame.equalTo(sf) }) {
                return matched
            }
            return screenForQuartzRect(winRect)
        }() else {
            return
        }

        OPDTouchLog.debug("FullScreen perform=\(placement.rawValue) pid=\(targetPid) nativeFS=\(isNativeFS)")

        if isNativeFS {
            if placement == .enterFullScreen {
                return
            }
            requestNativeFullScreen(false, window: win, pid: targetPid)
            if placement == .exitOnly {
                scheduleBurstRefresh()
            } else {
                waitForFullScreenExitThenLayout(
                    pid: targetPid,
                    window: win,
                    placement: placement,
                    preferredScreenFrame: targetScreen.frame,
                    attempt: 0
                )
            }
            return
        }

        if placement == .enterFullScreen {
            requestNativeFullScreen(true, window: win, pid: targetPid)
            scheduleBurstRefresh()
            return
        }

        let bundleID = NSRunningApplication(processIdentifier: targetPid)?.bundleIdentifier ?? ""
        let isBorderless = (bundleID != "com.apple.finder") &&
            (winRect.map { isBorderlessFullScreen(window: win, quartzRect: $0, frame: targetScreen.frame,
                                                   primaryHeight: CoordHelper.primaryScreenHeight) } ?? false)

        if isBorderless {
            guard isCurrentWindow(win, pid: targetPid) else { return }
            KeySender.escape(for: targetPid)
            if placement == .exitOnly {
                scheduleBurstRefresh()
            } else {
                // Exit borderless fullscreen first, then apply requested half/centered layout
                let work = DispatchWorkItem { [weak self] in
                    guard let self, self.isCurrentWindow(win, pid: targetPid) else { return }
                    _ = self.applyLayout(placement, to: win, appElem: appElem, primaryPid: targetPid, preferredScreenFrame: targetScreen.frame)
                    self.scheduleBurstRefresh()
                }
                layoutRetryWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: work)
            }
            return
        }

        // Already windowed (e.g., preview mode or manual tiling)
        if placement != .exitOnly && placement != .enterFullScreen {
            _ = applyLayout(placement, to: win, appElem: appElem, primaryPid: targetPid, preferredScreenFrame: targetScreen.frame)
        }
        scheduleBurstRefresh()
    }

    private func requestNativeFullScreen(_ desired: Bool, window: AXUIElement, pid: pid_t) {
        guard isCurrentWindow(window, pid: pid) else { return }
        let attribute = "AXFullScreen" as CFString
        var writable: DarwinBoolean = false
        let query = AXUIElementIsAttributeSettable(window, attribute, &writable)
        let write: AXError
        if query == .success && writable.boolValue {
            write = AXUIElementSetAttributeValue(window, attribute, desired ? kCFBooleanTrue : kCFBooleanFalse)
        } else {
            write = query == .success ? .attributeUnsupported : query
        }
        func canToggle() -> Bool {
            var value: CFTypeRef?
            let read = AXUIElementCopyAttributeValue(window, attribute, &value)
            return opdCanToggleFullScreen(desired: desired, read: read, current: (value as? NSNumber)?.boolValue)
                && isCurrentWindow(window, pid: pid)
        }
        opdFullScreenFallback(after: write, canToggle: canToggle, pressButton: {
            var button: CFTypeRef?
            let result = AXUIElementCopyAttributeValue(window, "AXFullScreenButton" as CFString, &button)
            guard result == .success else { return result }
            guard let axButton = opdWindowElement(button) else { return .invalidUIElement }
            guard canToggle() else { return .invalidUIElement }
            return AXUIElementPerformAction(axButton, kAXPressAction as CFString)
        }, sendShortcut: {
            KeySender.toggleFullScreen(for: pid)
        })
    }

    private func waitForFullScreenExitThenLayout(
        pid: pid_t,
        window: AXUIElement,
        placement: WindowPlacement,
        preferredScreenFrame: NSRect,
        attempt: Int
    ) {
        guard attempt < 22 else {
            scheduleBurstRefresh()
            return
        }

        let work = DispatchWorkItem { [weak self] in
            guard let self, self.isEnabled, !IsSecureEventInputEnabled(),
                  NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { return }
            if self.readBoolAttribute(window, attribute: "AXFullScreen") != false {
                self.waitForFullScreenExitThenLayout(
                    pid: pid,
                    window: window,
                    placement: placement,
                    preferredScreenFrame: preferredScreenFrame,
                    attempt: attempt + 1
                )
                return
            }

            // Give macOS a brief beat after Space transition finishes so visibleFrame & AXSize settle cleanly
            let applyWork = DispatchWorkItem { [weak self] in
                guard let self else { return }
                let app = self.applicationElement(for: pid)
                if self.isCurrentWindow(window, pid: pid),
                   self.readBoolAttribute(window, attribute: "AXFullScreen") == false {
                    let expected = self.applyLayout(placement, to: window, appElem: app, primaryPid: pid, preferredScreenFrame: preferredScreenFrame)
                    // Some apps (Safari/Electron) finish restoring their pre-fullscreen frame slightly late;
                    // verify once after 0.35s and re-apply if the window drifted away.
                    if let expectedRect = expected {
                        let verifyWork = DispatchWorkItem { [weak self] in
                            guard let self else { return }
                            let verifyApp = self.applicationElement(for: pid)
                            guard self.isCurrentWindow(window, pid: pid),
                                  self.readBoolAttribute(window, attribute: "AXFullScreen") == false,
                                  let current = self.readWindowQuartzRect(window) else {
                                return
                            }
                            let drifted = abs(current.origin.x - expectedRect.origin.x) > 24
                                || abs(current.origin.y - expectedRect.origin.y) > 24
                                || abs(current.width - expectedRect.width) > 24
                                || abs(current.height - expectedRect.height) > 24
                            if drifted {
                                self.setWindowQuartzFrame(expectedRect, on: window, appElem: verifyApp)
                            }
                        }
                        self.layoutRetryWork = verifyWork
                        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: verifyWork)
                    }
                }
                self.scheduleBurstRefresh()
            }
            self.layoutRetryWork = applyWork
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.24, execute: applyWork)
        }
        layoutRetryWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.12, execute: work)
    }

    @discardableResult
    private func applyLayout(
        _ placement: WindowPlacement,
        to window: AXUIElement,
        appElem: AXUIElement,
        primaryPid: pid_t,
        preferredScreenFrame: NSRect
    ) -> CGRect? {
        guard let screen = NSScreen.screens.first(where: { $0.frame.equalTo(preferredScreenFrame) })
            ?? screenForQuartzRect(readWindowQuartzRect(window)) else {
            return nil
        }
        let vf = screen.visibleFrame
        let primaryH = CoordHelper.primaryScreenHeight

        let x0 = round(vf.minX)
        let y0 = round(primaryH - vf.maxY)
        let w = round(vf.width)
        let h = round(vf.height)
        let leftW = floor(w / 2.0)
        let rightW = w - leftW
        let topH = floor(h / 2.0)
        let bottomH = h - topH

        let leftRect = CGRect(x: x0, y: y0, width: leftW, height: h)
        let rightRect = CGRect(x: x0 + leftW, y: y0, width: rightW, height: h)
        let topRect = CGRect(x: x0, y: y0, width: w, height: topH)
        let bottomRect = CGRect(x: x0, y: y0 + topH, width: w, height: bottomH)
        let fillRect = CGRect(x: x0, y: y0, width: w, height: h)

        let tlRect = CGRect(x: x0, y: y0, width: leftW, height: topH)
        let trRect = CGRect(x: x0 + leftW, y: y0, width: rightW, height: topH)
        let blRect = CGRect(x: x0, y: y0 + topH, width: leftW, height: bottomH)
        let brRect = CGRect(x: x0 + leftW, y: y0 + topH, width: rightW, height: bottomH)

        let slots: [CGRect]
        switch placement {
        case .exitOnly, .enterFullScreen:
            return nil
        case .leftHalf:
            slots = [leftRect]
        case .rightHalf:
            slots = [rightRect]
        case .topHalf:
            slots = [topRect]
        case .bottomHalf:
            slots = [bottomRect]
        case .fill:
            slots = [fillRect]
        case .arrangeLeftRight:
            slots = [leftRect, rightRect]
        case .arrangeLeftRightQuarters:
            slots = [leftRect, trRect, brRect]
        case .arrangeQuarters:
            slots = [tlRect, trRect, blRect, brRect]
        case .centered:
            let cw = round(w * 0.78)
            let ch = round(h * 0.82)
            slots = [CGRect(x: round(x0 + (w - cw) / 2.0), y: round(y0 + (h - ch) / 2.0), width: cw, height: ch)]
        }

        let primaryRect = slots[0]
        guard isCurrentWindow(window, pid: primaryPid),
              setWindowQuartzFrame(primaryRect, on: window, appElem: appElem) else { return nil }

        if slots.count > 1 {
            let companions = findCompanionWindows(excluding: window, maxCount: slots.count - 1)
            var arranged: [AXUIElement] = []
            for (slot, companion) in zip(slots.dropFirst(), companions) {
                guard isCurrentWindow(window, pid: primaryPid) else { return nil }
                if setWindowQuartzFrame(slot, on: companion.window, appElem: companion.appElem) {
                    arranged.append(companion.window)
                }
            }
            guard isCurrentWindow(window, pid: primaryPid) else { return nil }
            for companion in arranged.reversed() {
                _ = AXUIElementPerformAction(companion, kAXRaiseAction as CFString)
            }
            _ = AXUIElementPerformAction(window, kAXRaiseAction as CFString)
        }
        return primaryRect
    }

    @discardableResult
    private func setWindowQuartzFrame(_ rect: CGRect, on window: AXUIElement, appElem: AXUIElement) -> Bool {
        var size = rect.size
        var pos = rect.origin
        guard let sizeValue = AXValueCreate(.cgSize, &size), let posValue = AXValueCreate(.cgPoint, &pos) else { return false }
        let enhanced = "AXEnhancedUserInterface" as CFString
        let restoreUI = readBoolAttribute(appElem, attribute: "AXEnhancedUserInterface") == true
        // A second resize after moving is required by some Chromium windows.
        let result = opdWriteWindowFrame(enhancedUI: restoreUI, setEnhancedUI: { enabled in
            let status = AXUIElementSetAttributeValue(appElem, enhanced, enabled ? kCFBooleanTrue : kCFBooleanFalse)
            if status != .success { OPDTouchLog.error("AXEnhancedUserInterface update failed: \(status.rawValue)") }
            return status
        }, resize: {
            AXUIElementSetAttributeValue(window, kAXSizeAttribute as CFString, sizeValue)
        }, move: {
            AXUIElementSetAttributeValue(window, kAXPositionAttribute as CFString, posValue)
        })
        if result != .success { OPDTouchLog.debug("Window layout failed: AX error \(result.rawValue)") }
        return result == .success
    }

    // Match AX windows to on-screen CG windows by identity. Another Space can
    // contain a window of the same app with exactly the same frame and title.
    private typealias GetWindowID = @convention(c) (AXUIElement, UnsafeMutablePointer<CGWindowID>) -> AXError
    private static let getWindowID: GetWindowID? = {
        guard let symbol = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "_AXUIElementGetWindow") else { return nil }
        return unsafeBitCast(symbol, to: GetWindowID.self)
    }()

    private func findCompanionWindows(
        excluding primaryWindow: AXUIElement,
        maxCount: Int
    ) -> [(window: AXUIElement, appElem: AXUIElement)] {
        guard let getWindowID = Self.getWindowID,
              let windows = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else {
            return []
        }
        var owners: [CGWindowID: pid_t] = [:]
        let visible = windows.compactMap { info -> CGWindowID? in
            guard (info[kCGWindowLayer as String] as? NSNumber)?.intValue == 0,
                  ((info[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1) > 0.1,
                  let bounds = info[kCGWindowBounds as String] as? NSDictionary,
                  let rect = CGRect(dictionaryRepresentation: bounds), rect.width >= 220, rect.height >= 140,
                  let number = info[kCGWindowNumber as String] as? NSNumber,
                  let pid = (info[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value, pid > 0 else { return nil }
            owners[number.uint32Value] = pid
            return number.uint32Value
        }
        return opdCompanionWindows(visible: visible, owners: owners, maxCount: maxCount, load: { pid in
            guard let app = NSRunningApplication(processIdentifier: pid),
                  !Self.ignoredBundleIDs.contains(app.bundleIdentifier ?? "") else { return [:] }
            let appElem = applicationElement(for: pid)
            var list: CFTypeRef?
            guard AXUIElementCopyAttributeValue(appElem, kAXWindowsAttribute as CFString, &list) == .success,
                  let elements = list as? [AnyObject] else { return [:] }
            var candidates: [CGWindowID: (window: AXUIElement, appElem: AXUIElement)] = [:]
            for value in elements {
                guard let element = opdWindowElement(value), !CFEqual(element, primaryWindow) else { continue }
                var id = kCGNullWindowID
                if getWindowID(element, &id) == .success && id != kCGNullWindowID {
                    candidates[id] = (element, appElem)
                }
            }
            return candidates
        }, eligible: { candidate in
            guard readBoolAttribute(candidate.window, attribute: "AXFullScreen") != true,
                  readBoolAttribute(candidate.window, attribute: kAXMinimizedAttribute) == false,
                  readStringAttribute(candidate.window, attribute: kAXSubroleAttribute) == kAXStandardWindowSubrole else {
                return false
            }
            return opdCanArrangeWindow { attribute, writable in
                AXUIElementIsAttributeSettable(candidate.window, attribute, &writable)
            }
        })
    }

    // MARK: - AX Helpers

    private func applicationElement(for pid: pid_t) -> AXUIElement {
        let app = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(app, 0.20)
        return app
    }

    private func primaryWindow(of appElem: AXUIElement) -> AXUIElement? {
        for attribute in [kAXFocusedWindowAttribute, kAXMainWindowAttribute] {
            var value: CFTypeRef?
            switch AXUIElementCopyAttributeValue(appElem, attribute as CFString, &value) {
            case .success:
                return opdWindowElement(value)
            case .attributeUnsupported, .noValue, .notImplemented:
                continue
            default:
                return nil
            }
        }
        var windowsRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(appElem, kAXWindowsAttribute as CFString, &windowsRef) == .success,
              let list = windowsRef as? [AnyObject] else { return nil }
        return opdWindowElement(list.first)
    }

    private func readBoolAttribute(_ elem: AXUIElement, attribute: String) -> Bool? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(elem, attribute as CFString, &ref) == .success,
              let val = ref else {
            return nil
        }
        if let b = val as? Bool {
            return b
        }
        if CFGetTypeID(val) == CFBooleanGetTypeID() {
            return CFBooleanGetValue((val as! CFBoolean))
        }
        if let num = val as? NSNumber {
            return num.boolValue
        }
        return nil
    }

    private func readStringAttribute(_ elem: AXUIElement, attribute: String) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(elem, attribute as CFString, &ref) == .success else {
            return nil
        }
        return ref as? String
    }

    private func readWindowQuartzRect(_ window: AXUIElement) -> CGRect? {
        var posRef: CFTypeRef?
        var sizeRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(window, kAXPositionAttribute as CFString, &posRef) == .success,
              AXUIElementCopyAttributeValue(window, kAXSizeAttribute as CFString, &sizeRef) == .success,
              let pv = posRef, CFGetTypeID(pv) == AXValueGetTypeID(),
              let sv = sizeRef, CFGetTypeID(sv) == AXValueGetTypeID() else {
            return nil
        }
        var pos = CGPoint.zero
        var size = CGSize.zero
        guard AXValueGetValue(pv as! AXValue, .cgPoint, &pos),
              AXValueGetValue(sv as! AXValue, .cgSize, &size) else {
            return nil
        }
        return CGRect(origin: pos, size: size)
    }

    private func screenForQuartzRect(_ rect: CGRect?) -> NSScreen? {
        if let r = rect {
            let centerQuartz = CGPoint(x: r.midX, y: r.midY)
            let centerCocoa = CoordHelper.quartzToCocoa(centerQuartz)
            return CoordHelper.screenContaining(cocoaPoint: centerCocoa)
        }
        return NSScreen.main ?? NSScreen.screens.first
    }
}
