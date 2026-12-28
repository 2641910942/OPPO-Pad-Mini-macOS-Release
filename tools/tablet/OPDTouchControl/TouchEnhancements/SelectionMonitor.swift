// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import ApplicationServices
import Carbon.HIToolbox

struct EditMenuItems {
    var copyItem: AXUIElement?
    var cutItem: AXUIElement?
    var pasteItem: AXUIElement?
}

struct EditMenuCapabilities {
    var foundCopyMenuItem = false
    var canCopy = false
    var canCut = false
    var canPaste = false
}

private func sameElement(_ lhs: AXUIElement?, _ rhs: AXUIElement?) -> Bool {
    guard let lhs, let rhs else { return lhs == nil && rhs == nil }
    return CFEqual(lhs, rhs)
}

struct SelectionFocus: Equatable {
    let window: AXUIElement?
    let focused: AXUIElement?
    let webArea: AXUIElement?

    static func == (lhs: Self, rhs: Self) -> Bool {
        sameElement(lhs.window, rhs.window) && sameElement(lhs.focused, rhs.focused)
            && sameElement(lhs.webArea, rhs.webArea)
    }
}

struct SelectionIdentity: Equatable {
    let focus: SelectionFocus
    let element: AXUIElement
    let text: String
    let range: NSRange?

    static func == (lhs: Self, rhs: Self) -> Bool {
        lhs.focus == rhs.focus && sameElement(lhs.element, rhs.element)
            && lhs.range == rhs.range && lhs.text == rhs.text
    }
}

struct SelectionPoll {
    let focus: SelectionFocus
    let selection: SelectionIdentity?
    let copyEnabled: Bool?
}

struct SelectionSnapshot {
    let pid: pid_t
    let focus: SelectionFocus
    let hasSelection: Bool
    let selectedText: String
    let exactTopCenterCocoa: NSPoint?
    let handleGeometry: SelectionHandleGeometry?
    let canCut: Bool
    let canPaste: Bool
    let isEditable: Bool
    let frontBundleID: String
    let source: String
    var identity: SelectionIdentity?
    var windowFrame: NSRect?
    /// Copy menu state under the same rule the fast poll uses; nil when it was not read.
    var copyEnabled: Bool?

    func matches(_ previous: SelectionSnapshot) -> Bool {
        pid == previous.pid && focus == previous.focus && identity == previous.identity && frontBundleID == previous.frontBundleID &&
            source == previous.source && selectedText == previous.selectedText &&
            exactTopCenterCocoa == previous.exactTopCenterCocoa &&
            handleGeometry?.startCaretCocoa == previous.handleGeometry?.startCaretCocoa &&
            handleGeometry?.endCaretCocoa == previous.handleGeometry?.endCaretCocoa &&
            canCut == previous.canCut && canPaste == previous.canPaste
    }
}

/// Confined to SelectionMonitor's serial AX queue.
final class SelectionInspector {
    private static let editableRoles: Set<String> = [
        "AXTextField", "AXTextArea", "AXComboBox", "AXSearchField"
    ]

    private var cachedMenuItemsByPid: [pid_t: EditMenuItems] = [:]
    private var retryMenuAfter: TimeInterval = 0
    private var discoveryAttempts = 0

    private func applicationElement(for pid: pid_t) -> AXUIElement {
        let app = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(app, 0.20)
        return app
    }

    func attach(pid: pid_t, bundleID: String, operation: Operation) {
        cachedMenuItemsByPid.removeAll()
        retryMenuAfter = 0
        discoveryAttempts = 0
        guard !bundleID.hasPrefix("com.apple.") else { return }
        let app = applicationElement(for: pid)
        guard OPDSelectionCheck.mayWrite(operation, secure: IsSecureEventInputEnabled()),
              AXIsProcessTrusted(), NSRunningApplication(processIdentifier: pid)?.isActive == true else { return }
        AXUIElementSetAttributeValue(app, "AXManualAccessibility" as CFString, kCFBooleanTrue)
    }

    func invalidateCaches(for pid: pid_t) {
        cachedMenuItemsByPid.removeValue(forKey: pid)
        retryMenuAfter = 0
        discoveryAttempts = 0
    }

    func readCachedEditMenuCapabilities(pid: pid_t) -> EditMenuCapabilities {
        var items = editMenuItems(for: pid)
        var caps = EditMenuCapabilities()
        if let c = items.copyItem {
            if let enabled = queryAXEnabled(c) {
                caps.foundCopyMenuItem = true
                caps.canCopy = enabled
            } else {
                // Cached AXUIElement went stale (app rebuilt its menu bar) -> rescan once
                cachedMenuItemsByPid.removeValue(forKey: pid)
                items = editMenuItems(for: pid)
                if let freshC = items.copyItem, let enabled = queryAXEnabled(freshC) {
                    caps.foundCopyMenuItem = true
                    caps.canCopy = enabled
                }
            }
        }
        if let x = items.cutItem { caps.canCut = isAXEnabled(x) }
        if let v = items.pasteItem { caps.canPaste = isAXEnabled(v) }
        return caps
    }

    private func element(_ parent: AXUIElement, _ attribute: String) -> AXUIElement? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(parent, attribute as CFString, &ref) == .success,
              let value = ref, CFGetTypeID(value) == AXUIElementGetTypeID() else { return nil }
        let element = value as! AXUIElement
        AXUIElementSetMessagingTimeout(element, 0.20)
        return element
    }

    private func role(of element: AXUIElement) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, kAXRoleAttribute as CFString, &ref) == .success else { return nil }
        return ref as? String
    }

    private func protectedInput(_ element: AXUIElement?) -> Bool {
        if IsSecureEventInputEnabled() { return true }
        guard let element else { return false }
        var subrole: CFTypeRef?
        AXUIElementCopyAttributeValue(element, kAXSubroleAttribute as CFString, &subrole)
        return subrole as? String == "AXSecureTextField" || role(of: element) == "AXSecureTextField"
    }

    private func focusedWindow(of app: AXUIElement) -> AXUIElement? {
        element(app, kAXFocusedWindowAttribute) ?? element(app, kAXMainWindowAttribute)
    }

    private func windowFrame(_ window: AXUIElement, displays: DisplayGeometry) -> NSRect? {
        var pos: CFTypeRef?
        var size: CFTypeRef?
        guard AXUIElementCopyAttributeValue(window, kAXPositionAttribute as CFString, &pos) == .success,
              AXUIElementCopyAttributeValue(window, kAXSizeAttribute as CFString, &size) == .success,
              let pos, CFGetTypeID(pos) == AXValueGetTypeID(),
              let size, CFGetTypeID(size) == AXValueGetTypeID() else { return nil }
        var origin = CGPoint.zero
        var dimensions = CGSize.zero
        guard AXValueGetValue(pos as! AXValue, .cgPoint, &origin),
              AXValueGetValue(size as! AXValue, .cgSize, &dimensions) else { return nil }
        return NSRect(x: origin.x, y: displays.primaryHeight - origin.y - dimensions.height,
                      width: dimensions.width, height: dimensions.height)
    }

    private func currentFocus(app: AXUIElement, bundleID: String, poll: Bool) -> SelectionFocus {
        let focused = element(app, kAXFocusedUIElementAttribute)
        let owner = focused.flatMap { element($0, kAXWindowAttribute) }
        guard let window = OPDSelectionCheck.validWindow(focusedWindow(of: app), fieldOwner: owner) else {
            return SelectionFocus(window: nil, focused: nil, webArea: nil)
        }
        var webArea: AXUIElement?
        if !bundleID.hasPrefix("com.apple.") {
            // Resolve the live ancestor on each read. A background tab can keep a valid AXWebArea for hours.
            var node = focused
            for _ in 0..<8 {
                guard let current = node, !sameElement(current, window) else { break }
                if role(of: current) == "AXWebArea" {
                    webArea = current
                    break
                }
                node = element(current, kAXParentAttribute)
            }

            // Some Electron windows expose only a generic container as focus.
            if webArea == nil, (!poll || discoveryAttempts < 5),
               focused == nil || sameElement(focused, window) || focused.flatMap({ role(of: $0) }) == "AXGroup" {
                webArea = visibleWebArea(in: window)
                if poll && webArea == nil { discoveryAttempts += 1 }
            }
            // A detailed read can find a web view after the discovery budget ran out.
            if webArea != nil { discoveryAttempts = 0 }
        }
        return SelectionFocus(window: window, focused: focused, webArea: webArea)
    }

    private func visibleWebArea(in window: AXUIElement) -> AXUIElement? {
        var queue = [window]
        var index = 0
        var candidate: AXUIElement?
        let deadline = ProcessInfo.processInfo.systemUptime + 0.10
        while index < queue.count && index < 90 && ProcessInfo.processInfo.systemUptime < deadline {
            let node = queue[index]
            index += 1
            var hidden: CFTypeRef?
            if AXUIElementCopyAttributeValue(node, "AXHidden" as CFString, &hidden) == .success,
               hidden as? Bool == true { continue }
            if role(of: node) == "AXWebArea" {
                if let owner = element(node, kAXWindowAttribute), !sameElement(owner, window) { continue }
                // AXChildren can include multiple tabs. Never guess which one's selection to use.
                if let candidate, !sameElement(candidate, node) { return nil }
                candidate = node
                continue
            }
            var children: CFTypeRef?
            if AXUIElementCopyAttributeValue(node, kAXVisibleChildrenAttribute as CFString, &children) != .success {
                _ = AXUIElementCopyAttributeValue(node, kAXChildrenAttribute as CFString, &children)
            }
            if let nodes = children as? [AXUIElement] {
                queue.append(contentsOf: nodes.prefix(20))
            }
        }
        return index == queue.count ? candidate : nil
    }

    private struct ReadSelection {
        let identity: SelectionIdentity
        let markerRange: CFTypeRef?
        let range: CFRange?
    }

    private func selection(in elem: AXUIElement, focus: SelectionFocus) -> ReadSelection? {
        if !sameElement(elem, focus.focused) && protectedInput(elem) { return nil }
        var marker: CFTypeRef?
        var text = ""
        if AXUIElementCopyAttributeValue(elem, "AXSelectedTextMarkerRange" as CFString, &marker) == .success,
           let value = marker, let string = AXTextMarkerBridge.stringForRange(element: elem, range: value),
           !string.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            text = string
        } else {
            marker = nil
            if let string = readSelectedText(elem), !string.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                text = string
            }
        }
        let range = AXTextMarkerBridge.selectedRange(element: elem)
        guard !text.isEmpty || range != nil else { return nil }
        let identity = SelectionIdentity(focus: focus, element: elem, text: text,
                                         range: range.map { NSRange(location: $0.location, length: $0.length) })
        return ReadSelection(identity: identity, markerRange: marker, range: range)
    }

    func poll(pid: pid_t, bundleID: String) -> SelectionPoll {
        let focus = currentFocus(app: applicationElement(for: pid), bundleID: bundleID, poll: true)
        guard !protectedInput(focus.focused) else {
            return SelectionPoll(focus: focus, selection: nil, copyEnabled: nil)
        }
        var candidates = [AXUIElement]()
        if let area = focus.webArea { candidates.append(area) }
        if let field = focus.focused, !sameElement(field, focus.webArea) { candidates.append(field) }
        let selected = firstSelection(in: candidates[...], focus: focus)
        var copyEnabled: Bool?
        if !bundleID.hasPrefix("com.apple."), focus.webArea == nil {
            let caps = readCachedEditMenuCapabilities(pid: pid)
            if caps.foundCopyMenuItem { copyEnabled = caps.canCopy }
        }
        return SelectionPoll(focus: focus, selection: selected?.identity, copyEnabled: copyEnabled)
    }

    func isCurrent(_ snapshot: SelectionSnapshot) -> Bool {
        let app = applicationElement(for: snapshot.pid)
        let focus = currentFocus(app: app, bundleID: snapshot.frontBundleID, poll: false)
        guard focus.window != nil,
              OPDSelectionCheck.acceptsAction(original: snapshot.focus, current: focus, protected: protectedInput(focus.focused)) else { return false }
        if let expected = snapshot.identity {
            return selection(in: expected.element, focus: focus)?.identity == expected
        }
        if snapshot.source == "MenuCopyEnabled" {
            return readCachedEditMenuCapabilities(pid: snapshot.pid).canCopy
        }
        guard !snapshot.hasSelection, let field = focus.focused, checkEditable(field),
              selection(in: field, focus: focus) == nil else { return false }
        return confirmsEmptyField(field)
    }

    private func confirmsEmptyField(_ field: AXUIElement) -> Bool {
        let length = AXTextMarkerBridge.selectedRange(element: field, allowEmpty: true)?.length
            ?? AXTextMarkerBridge.webKitSelectionLength(element: field)
        return OPDSelectionCheck.confirmsEmpty(length)
    }

    func inspect(pid: pid_t, bundleID: String, atQuartzPoint point: CGPoint, allowMenuFallback: Bool,
                 displays: DisplayGeometry) -> SelectionSnapshot {
        let app = applicationElement(for: pid)
        let focus = currentFocus(app: app, bundleID: bundleID, poll: false)
        let isProtected = protectedInput(focus.focused)
        guard focus.window != nil, !isProtected else {
            return SelectionSnapshot(pid: pid, focus: focus, hasSelection: false, selectedText: "", exactTopCenterCocoa: nil,
                                     handleGeometry: nil, canCut: false, canPaste: false,
                                     isEditable: false, frontBundleID: bundleID,
                                     source: isProtected ? "protected" : "unavailable")
        }
        var candidates: [AXUIElement] = []
        if let webArea = focus.webArea { candidates.append(webArea) }
        if let focused = focus.focused {
            if !sameElement(focus.webArea, focused) { candidates.append(focused) }
            appendParents(of: focused, depth: 3, into: &candidates)
        }
        var selected = firstSelection(in: candidates[...], focus: focus)
        if selected == nil {
            var hit: AXUIElement?
            if AXUIElementCopyElementAtPosition(app, Float(point.x), Float(point.y), &hit) == .success,
               let hit, !candidates.contains(where: { sameElement(hit, $0) }),
               focus.window == nil || sameElement(element(hit, kAXWindowAttribute), focus.window) {
                let previousCount = candidates.count
                candidates.append(hit)
                appendParents(of: hit, depth: 3, into: &candidates)
                selected = firstSelection(in: candidates.dropFirst(previousCount), focus: focus)
            }
        }

        var source = "none"
        var exactTopCenter: NSPoint?
        var handleGeom: SelectionHandleGeometry?
        if let selected {
            let elem = selected.identity.element
            if let marker = selected.markerRange {
                source = "AXTextMarkerRange"
                handleGeom = AXTextMarkerBridge.webKitGeometry(element: elem, markerRange: marker, displays: displays)
                if let rect = AXTextMarkerBridge.boundsForRange(element: elem, range: marker) {
                    exactTopCenter = topCenter(rect, displays: displays)
                }
            } else {
                source = selected.identity.text.isEmpty ? "AXSelectedTextRange" : "AXSelectedText"
            }
            if var range = selected.range {
                if handleGeom == nil {
                    handleGeom = AXTextMarkerBridge.cfRangeGeometry(element: elem, range: range, displays: displays)
                }
                if exactTopCenter == nil, let value = AXValueCreate(.cfRange, &range) {
                    exactTopCenter = readSelectedRangeBoundsTopCenter(elem, range: value, displays: displays)
                }
            }
            if handleGeom == nil, AXTextMarkerBridge.isPDFDocumentContainer(elem) {
                handleGeom = AXTextMarkerBridge.pdfContainerGeometry(container: elem, displays: displays)
            }
            exactTopCenter = exactTopCenter ?? topCenterFromHandles(handleGeom)
        }

        let isEditable = candidates.contains(where: checkEditable)
        let isWebAreaApp = focus.webArea != nil
        let canUseMenu = allowMenuFallback && focus.window != nil && !bundleID.hasPrefix("com.apple.") && !isWebAreaApp
        var caps = EditMenuCapabilities()
        if !isWebAreaApp && (selected != nil || canUseMenu) {
            caps = readCachedEditMenuCapabilities(pid: pid)
        }
        if selected == nil && canUseMenu && caps.canCopy { source = "MenuCopyEnabled" }
        let mayEdit = selected != nil || source == "MenuCopyEnabled"
            || (isEditable && focus.focused.map(confirmsEmptyField) == true)
        return SelectionSnapshot(
            pid: pid, focus: focus,
            hasSelection: selected != nil || source == "MenuCopyEnabled",
            selectedText: selected?.identity.text ?? "",
            exactTopCenterCocoa: exactTopCenter,
            handleGeometry: handleGeom,
            canCut: focus.focused != nil && (caps.canCut || isEditable),
            canPaste: mayEdit && focus.focused != nil && (caps.canPaste || isEditable),
            isEditable: mayEdit && focus.focused != nil && (caps.canCut || isEditable),
            frontBundleID: bundleID,
            source: source,
            identity: selected?.identity,
            windowFrame: exactTopCenter == nil ? focus.window.flatMap { windowFrame($0, displays: displays) } : nil,
            copyEnabled: !bundleID.hasPrefix("com.apple.") && !isWebAreaApp && caps.foundCopyMenuItem ? caps.canCopy : nil
        )
    }

    private func firstSelection(in elements: ArraySlice<AXUIElement>, focus: SelectionFocus) -> ReadSelection? {
        OPDSelectionCheck.preferredSelection(in: elements, read: { selection(in: $0, focus: focus) },
                                            hasText: { !$0.identity.text.isEmpty })
    }

    private func topCenterFromHandles(_ geom: SelectionHandleGeometry?) -> NSPoint? {
        guard let g = geom else { return nil }
        if let s = g.startCaretCocoa, let e = g.endCaretCocoa {
            return NSPoint(x: (s.minX + e.maxX) / 2, y: max(s.maxY, e.maxY))
        } else if let s = g.startCaretCocoa {
            return NSPoint(x: s.minX + 60, y: s.maxY)
        } else if let e = g.endCaretCocoa {
            return NSPoint(x: e.maxX - 60, y: e.maxY)
        }
        return nil
    }

    private func appendParents(of elem: AXUIElement, depth: Int, into list: inout [AXUIElement]) {
        var curr = elem
        for _ in 0..<depth {
            guard let pe = element(curr, kAXParentAttribute) else { break }
            if !list.contains(where: { CFEqual($0, pe) }) { list.append(pe) }
            curr = pe
        }
    }

    private func readSelectedText(_ elem: AXUIElement) -> String? {
        var val: CFTypeRef?
        if AXUIElementCopyAttributeValue(elem, kAXSelectedTextAttribute as CFString, &val) == .success,
           let s = val as? String {
            return s
        }
        return nil
    }

    private func topCenter(_ rect: CGRect, displays: DisplayGeometry) -> NSPoint? {
        guard rect.width >= 1, rect.height >= 6, rect.width < 2000, rect.height < 1200,
              let cocoaRect = displays.visibleRect(rect) else { return nil }
        return NSPoint(x: cocoaRect.midX, y: cocoaRect.maxY)
    }

    private func readSelectedRangeBoundsTopCenter(_ elem: AXUIElement, range: AXValue, displays: DisplayGeometry) -> NSPoint? {
        var bounds: CFTypeRef?
        guard AXUIElementCopyParameterizedAttributeValue(elem, kAXBoundsForRangeParameterizedAttribute as CFString, range, &bounds) == .success,
              let value = bounds, CFGetTypeID(value) == AXValueGetTypeID() else { return nil }
        var rect = CGRect.zero
        guard AXValueGetValue(value as! AXValue, .cgRect, &rect) else { return nil }
        return topCenter(rect, displays: displays)
    }

    private func checkEditable(_ elem: AXUIElement) -> Bool {
        var roleRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(elem, kAXRoleAttribute as CFString, &roleRef) == .success,
           let role = roleRef as? String {
            if Self.editableRoles.contains(role) {
                return true
            }
        }
        var settable: DarwinBoolean = false
        if AXUIElementIsAttributeSettable(elem, kAXValueAttribute as CFString, &settable) == .success,
           settable.boolValue {
            var dummy: CFTypeRef?
            if AXUIElementCopyAttributeValue(elem, kAXSelectedTextRangeAttribute as CFString, &dummy) == .success {
                return true
            }
        }
        return false
    }

    private func queryAXEnabled(_ elem: AXUIElement) -> Bool? {
        var enabledRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(elem, kAXEnabledAttribute as CFString, &enabledRef) == .success else {
            return nil
        }
        return (enabledRef as? Bool) == true
    }

    private func isAXEnabled(_ elem: AXUIElement) -> Bool {
        queryAXEnabled(elem) == true
    }

    private func editMenuItems(for pid: pid_t) -> EditMenuItems {
        if let cached = cachedMenuItemsByPid[pid], cached.copyItem != nil {
            return cached
        }
        let now = ProcessInfo.processInfo.systemUptime
        guard now >= retryMenuAfter else { return EditMenuItems() }
        retryMenuAfter = now + 1.5
        let appElem = applicationElement(for: pid)
        var result = EditMenuItems()

        var topItemsRef: CFTypeRef?
        guard let menuBar = element(appElem, kAXMenuBarAttribute),
              AXUIElementCopyAttributeValue(menuBar, kAXChildrenAttribute as CFString, &topItemsRef) == .success,
              let topItems = topItemsRef as? [AXUIElement] else {
            return result
        }

        for topItem in topItems.prefix(10).dropFirst() {
            var subMenusRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(topItem, kAXChildrenAttribute as CFString, &subMenusRef) == .success,
                  let subMenus = subMenusRef as? [AXUIElement],
                  let menu = subMenus.first else {
                continue
            }
            var itemsRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(menu, kAXChildrenAttribute as CFString, &itemsRef) == .success,
                  let items = itemsRef as? [AXUIElement] else {
                continue
            }
            var menuCopy: AXUIElement?
            var menuCut: AXUIElement?
            var menuPaste: AXUIElement?
            for item in items {
                var cmdCharRef: CFTypeRef?
                guard AXUIElementCopyAttributeValue(item, kAXMenuItemCmdCharAttribute as CFString, &cmdCharRef) == .success,
                      let ch = (cmdCharRef as? String)?.uppercased(),
                      ch == "C" || ch == "X" || ch == "V" else {
                    continue
                }
                var modRef: CFTypeRef?
                if AXUIElementCopyAttributeValue(item, kAXMenuItemCmdModifiersAttribute as CFString, &modRef) == .success,
                   let mods = modRef as? Int, mods != 0 {
                    continue
                }
                if ch == "C" && menuCopy == nil { menuCopy = item }
                if ch == "X" && menuCut == nil { menuCut = item }
                if ch == "V" && menuPaste == nil { menuPaste = item }
            }
            if menuCopy != nil {
                result.copyItem = menuCopy
                result.cutItem = menuCut
                result.pasteItem = menuPaste
                break
            }
        }

        if result.copyItem != nil {
            retryMenuAfter = 0
            cachedMenuItemsByPid[pid] = result
        }
        return result
    }
}

final class SelectionMonitor {
    private let inspector = SelectionInspector()
    private let axQueue = DispatchQueue(label: "org.unixnu.OPDTouchControl.selection", qos: .userInitiated)
    private var pendingInspection: DispatchWorkItem?
    private var readGeneration = 0
    private var pollInFlight = false
    private var globalMonitors: [Any] = []
    private var localMonitors: [Any] = []
    private var workspaceObserver: NSObjectProtocol?

    private var axObserver: AXObserver?
    private var pendingAttachment: BlockOperation?
    private var observedPid: pid_t = 0
    private var observedWebArea: AXUIElement?
    private var observedWindow: AXUIElement?
    private var deferredRead: DispatchWorkItem?
    private var deferredComparison = OPDDeferredComparison()
    private var lastPoll: SelectionPoll?
    private var presentedSincePoll: SelectionIdentity?
    private var baseline = OPDSelectionBaseline()

    private var isPointerDown = false
    private var pointerDownUptime: TimeInterval = 0
    private var suppressUntilUptime: TimeInterval = 0
    private var downCocoaPt: NSPoint = .zero
    private var lastEventCocoaPt: NSPoint = .zero
    private var lastEventUptime: TimeInterval = 0
    private var lastUpCocoaPt: NSPoint = .zero
    private var lastUpTime: TimeInterval = 0
    private var lastTouchLiftPt: NSPoint = .zero
    private var lastTouchLiftTime: TimeInterval = 0
    private var lastShown: SelectionSnapshot?
    private var pendingCheckWork: DispatchWorkItem?
    private var checkAfterLift = false

    private var isPointerActivelyDown: Bool {
        if let hw = hardwareTouchAnchorProvider?(), hw.isFingerDown {
            return true
        }
        guard isPointerDown else { return false }
        if ProcessInfo.processInfo.systemUptime - pointerDownUptime > 3.0 {
            isPointerDown = false
            return false
        }
        return true
    }

    private(set) var isEnabled = false

    func setEnabled(_ enabled: Bool, skipExistingSelection: Bool) {
        guard enabled != isEnabled else { return }
        isEnabled = enabled
        invalidateReads()
        lastShown = nil
        isPointerDown = false
        downCocoaPt = .zero
        lastUpTime = 0
        lastEventUptime = 0
        lastTouchLiftTime = 0
        suppressUntilUptime = 0
        if enabled, let front = NSWorkspace.shared.frontmostApplication {
            attachToFrontApp(front, baselineOnly: skipExistingSelection)
        } else {
            clearComparison()
            detachAXObserver()
        }
    }
    var onPointerAction: ((NSEvent) -> Void)?
    var isBarVisible: () -> Bool = { false }
    var isDraggingHandle: () -> Bool = { false }
    var isPointInsideOwnUI: (NSPoint) -> Bool = { _ in false }
    /// Live direct-touch coordinates from GT9966 HID hardware (accurate even when NSEvent.mouseLocation stays parked!).
    var hardwareTouchAnchorProvider: (() -> (point: NSPoint, uptime: TimeInterval, isFingerDown: Bool))?

    var onSelectionDetected: ((NSPoint, Bool, SelectionSnapshot) -> Void)?
    var onDismissRequested: (() -> Void)?
    var onScrollPauseRequested: (() -> Void)?

    private static let ignoredBundleIDs: Set<String> = [
        OPDTouchConstants.bundleID,
        "com.apple.loginwindow",
        "com.apple.SecurityAgent",
        "com.apple.dock",
        "com.apple.controlcenter",
        "com.apple.notificationcenterui"
    ]

    private static func shouldIgnoreBundleID(_ bundleID: String) -> Bool {
        ignoredBundleIDs.contains(bundleID) || bundleID.contains(".inputmethod.")
    }

    func invalidateReads() {
        readGeneration += 1
        deferredComparison.cancel()
        deferredRead?.cancel()
        deferredRead = nil
        pendingInspection?.cancel()
        pendingInspection = nil
        pendingCheckWork?.cancel()
        pendingCheckWork = nil
        checkAfterLift = false
    }

    func dismissSelection() {
        invalidateReads()
        observeSelectionWindow(nil)
        lastShown = nil
        onDismissRequested?()
    }

    func performAction(_ snapshot: SelectionSnapshot, keepOpen: Bool = false, action: @escaping (pid_t) -> Void) {
        let pid = snapshot.pid
        guard isEnabled, observedPid == pid, !IsSecureEventInputEnabled() else { return }
        if !keepOpen { dismissSelection() }
        let generation = readGeneration
        axQueue.async { [weak self, inspector] in
            let valid = inspector.isCurrent(snapshot)
            DispatchQueue.main.async { [weak self] in
                guard let self, generation == self.readGeneration, self.isEnabled, self.observedPid == pid else { return }
                guard valid, !IsSecureEventInputEnabled(), AXIsProcessTrusted(),
                      NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else {
                    self.dismissSelection()
                    return
                }
                action(pid)
                if keepOpen { self.scheduleComparison() }
            }
        }
    }

    func notifyScrollOrGesture() {
        guard isEnabled else { return }
        let hasPendingSelection = pendingCheckWork != nil || pendingInspection != nil || checkAfterLift
        isPointerDown = false
        invalidateReads()
        suppressUntilUptime = ProcessInfo.processInfo.systemUptime + 0.50
        onScrollPauseRequested?()

        // A single trailing read follows the last scroll or window event.
        if lastShown?.exactTopCenterCocoa != nil {
            scheduleCheck(trigger: "scrollSettled", point: bestFallbackPointCocoa(), delay: 0.55)
        } else if hasPendingSelection {
            handleAXSelectionChanged()
        }
    }

    func refreshAfterHandleDrag(fallbackCocoaPt: NSPoint) {
        invalidateReads()
        lastShown = nil
        scheduleCheck(trigger: "handleDragEnd", point: fallbackCocoaPt, delay: 0.14)
    }

    private func scheduleCheck(trigger: String, point: NSPoint, delay: TimeInterval,
                               allowEmptyPasteBar: Bool = false, retryDelay: TimeInterval? = nil) {
        pendingCheckWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.pendingCheckWork = nil
            defer { self.runDueComparison() }
            self.checkAfterLift = self.isPointerActivelyDown
            guard !self.checkAfterLift else { return }
            self.evaluateSelection(trigger: trigger, fallbackCocoaPt: point,
                                   allowEmptyPasteBar: allowEmptyPasteBar, retryDelay: retryDelay)
        }
        pendingCheckWork = work
        let wait = OPDSelectionCheck.delay(delay, now: ProcessInfo.processInfo.systemUptime,
                                          suppressedUntil: suppressUntilUptime)
        DispatchQueue.main.asyncAfter(deadline: .now() + wait, execute: work)
    }

    func start() {
        stop()

        let buttons: NSEvent.EventTypeMask = [.leftMouseDown, .rightMouseDown, .otherMouseDown]
        let downMon = NSEvent.addGlobalMonitorForEvents(matching: buttons) { [weak self] evt in
            self?.onPointerAction?(evt)
            if evt.type == .leftMouseDown {
                self?.handleMouseDown(evt)
            } else if evt.type == .rightMouseDown {
                self?.dismissSelection()
            }
        }
        // NOTE: NEVER register global .leftMouseDragged / .mouseMoved / .directTouch monitors!
        // Continuous motion global monitors interfere with macOS 27.3 + Opd2515TouchHid Safari scrolling.
        let upMon = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseUp]) { [weak self] evt in
            self?.handleMouseUp(evt)
        }
        let scrollDismissMon = NSEvent.addGlobalMonitorForEvents(matching: [.scrollWheel, .beginGesture, .magnify, .smartMagnify, .rotate]) { [weak self] evt in
            if evt.type == .scrollWheel { self?.onPointerAction?(evt) }
            self?.notifyScrollOrGesture()
        }
        let otherDismissMon = NSEvent.addGlobalMonitorForEvents(matching: [.keyDown]) { [weak self] event in
            guard let self, event.cgEvent?.getIntegerValueField(.eventSourceUserData) != OPDTouchConstants.syntheticEventTag else { return }
            self.dismissSelection()
            if event.modifierFlags.contains(.shift) || (event.modifierFlags.contains(.command) && event.keyCode == kVK_ANSI_A) {
                self.scheduleComparison()
            }
        }

        let gestures: NSEvent.EventTypeMask = [.scrollWheel, .beginGesture, .magnify, .smartMagnify]
        let localScrollMon = NSEvent.addLocalMonitorForEvents(matching: buttons.union(gestures)) { [weak self] evt in
            switch evt.type {
            case .leftMouseDown, .rightMouseDown, .otherMouseDown:
                self?.onPointerAction?(evt)
            default:
                if evt.type == .scrollWheel { self?.onPointerAction?(evt) }
                self?.notifyScrollOrGesture()
            }
            return evt
        }

        globalMonitors = [downMon, upMon, scrollDismissMon, otherDismissMon].compactMap { $0 }
        localMonitors = [localScrollMon].compactMap { $0 }

        workspaceObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            self?.isPointerDown = false
            self?.dismissSelection()
            if let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication {
                self?.attachToFrontApp(app)
            }
        }

        if let front = NSWorkspace.shared.frontmostApplication {
            attachToFrontApp(front)
        }
    }

    func stop() {
        invalidateReads()
        lastShown = nil
        clearComparison()
        for mon in globalMonitors {
            NSEvent.removeMonitor(mon)
        }
        globalMonitors.removeAll()
        for mon in localMonitors {
            NSEvent.removeMonitor(mon)
        }
        localMonitors.removeAll()
        if let obs = workspaceObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
            workspaceObserver = nil
        }
        detachAXObserver()
    }

    // MARK: - Frontmost App Attachment (AXObserver + Third-Party AX Prep + Event-Driven Comparison)

    private func detachAXObserver() {
        pendingAttachment?.cancel()
        pendingAttachment = nil
        if let obs = axObserver {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)
        }
        axObserver = nil
        observedPid = 0
        observedWebArea = nil
        observedWindow = nil
        checkAfterLift = false
    }

    private func attachToFrontApp(_ app: NSRunningApplication, baselineOnly: Bool = false) {
        detachAXObserver()
        clearComparison()
        isPointerDown = false
        guard isEnabled, AXIsProcessTrusted() else { return }

        let pid = app.processIdentifier
        let bundleID = app.bundleIdentifier ?? ""
        guard pid != ProcessInfo.processInfo.processIdentifier, !Self.shouldIgnoreBundleID(bundleID) else { return }

        observedPid = pid
        let attachment = BlockOperation()
        attachment.addExecutionBlock { [weak attachment, inspector] in
            guard let attachment, !attachment.isCancelled else { return }
            inspector.attach(pid: pid, bundleID: bundleID, operation: attachment)
        }
        pendingAttachment = attachment
        axQueue.async { attachment.start() }

        var obs: AXObserver?
        let refcon = Unmanaged.passUnretained(self).toOpaque()
        let err = AXObserverCreate(pid, { observer, element, name, userInfo in
            guard let userInfo else { return }
            let mon = Unmanaged<SelectionMonitor>.fromOpaque(userInfo).takeUnretainedValue()
            guard mon.axObserver === observer else { return }
            if name as String == kAXUIElementDestroyedNotification {
                if sameElement(element, mon.observedWindow) {
                    mon.observedWindow = nil
                    mon.handleFocusChanged()
                }
            } else if name as String == kAXWindowMovedNotification || name as String == kAXWindowResizedNotification {
                if mon.lastShown != nil || mon.isBarVisible() { mon.notifyScrollOrGesture() }
            } else if name as String == kAXSelectedTextChangedNotification {
                mon.handleAXSelectionChanged()
            } else {
                mon.handleFocusChanged()
            }
        }, &obs)

        if err == .success, let observer = obs {
            let appElem = AXUIElementCreateApplication(pid)
            AXUIElementSetMessagingTimeout(appElem, 0.10)
            AXObserverAddNotification(observer, appElem, kAXWindowMovedNotification as CFString, refcon)
            AXObserverAddNotification(observer, appElem, kAXWindowResizedNotification as CFString, refcon)
            AXObserverAddNotification(observer, appElem, kAXSelectedTextChangedNotification as CFString, refcon)
            AXObserverAddNotification(observer, appElem, kAXFocusedWindowChangedNotification as CFString, refcon)
            AXObserverAddNotification(observer, appElem, kAXMainWindowChangedNotification as CFString, refcon)
            AXObserverAddNotification(observer, appElem, kAXFocusedUIElementChangedNotification as CFString, refcon)
            CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
            axObserver = observer
        }

        // Safari and Finder rely on native selection notifications.
        if bundleID != "com.apple.Safari" && bundleID != "com.apple.finder" {
            baseline.start(skipExisting: baselineOnly)
            compareSelection(expectedPid: pid, bundleID: bundleID)
            scheduleComparison()
        }
    }

    // Closing the last window can leave the same app active, with no new focus event.
    private func observeSelectionWindow(_ window: AXUIElement?) {
        guard !sameElement(observedWindow, window), let observer = axObserver else { return }
        let notification = kAXUIElementDestroyedNotification as CFString
        if let previous = observedWindow {
            AXObserverRemoveNotification(observer, previous, notification)
        }
        observedWindow = OPDSelectionCheck.observedWindow(window) { target in
            let status = AXObserverAddNotification(observer, target, notification, Unmanaged.passUnretained(self).toOpaque())
            return status == .success || status == .notificationAlreadyRegistered
        }
    }

    private func updateObservedWebArea(_ area: AXUIElement?) {
        guard !sameElement(observedWebArea, area), let observer = axObserver else { return }
        let notification = kAXSelectedTextChangedNotification as CFString
        if let previous = observedWebArea {
            AXObserverRemoveNotification(observer, previous, notification)
        }
        observedWebArea = area
        if let area {
            AXObserverAddNotification(observer, area, notification, Unmanaged.passUnretained(self).toOpaque())
        }
    }

    private func handleFocusChanged() {
        let pid = observedPid
        presentedSincePoll = nil
        updateObservedWebArea(nil)
        lastPoll = nil
        axQueue.async { [inspector] in inspector.invalidateCaches(for: pid) }
        dismissSelection()
        handleAXSelectionChanged()
    }

    // Electron and some PDF hosts publish their AX selection after the input
    // event. Coalesce each burst into one late comparison, never a timer loop.
    private func scheduleComparison() {
        guard isEnabled, let front = NSWorkspace.shared.frontmostApplication,
              front.processIdentifier == observedPid, let bundleID = front.bundleIdentifier,
              bundleID != "com.apple.Safari", bundleID != "com.apple.finder" else { return }
        deferredComparison.cancel()
        deferredRead?.cancel()
        let pid = observedPid
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.isEnabled, self.observedPid == pid else { return }
            self.deferredRead = nil
            self.deferredComparison.request()
            self.runDueComparison()
        }
        deferredRead = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.55, execute: work)
    }

    private func clearComparison() {
        presentedSincePoll = nil
        deferredComparison.cancel()
        deferredRead?.cancel()
        deferredRead = nil
        lastPoll = nil
    }

    private func runDueComparison() {
        guard deferredComparison.takeIfIdle(inspecting: pendingInspection != nil,
                                            scheduled: pendingCheckWork != nil, comparing: pollInFlight),
              isEnabled, let front = NSWorkspace.shared.frontmostApplication,
              front.processIdentifier == observedPid, let bundleID = front.bundleIdentifier else { return }
        compareSelection(expectedPid: observedPid, bundleID: bundleID)
    }

    private var canReadSelection: Bool {
        isEnabled && !IsSecureEventInputEnabled() && !isDraggingHandle() && !isPointerActivelyDown
            && ProcessInfo.processInfo.systemUptime >= suppressUntilUptime && AXIsProcessTrusted()
    }

    private func compareSelection(expectedPid: pid_t, bundleID: String) {
        let baselineOnly = baseline.pending
        // Only the baseline may be read during the first touch. It records an old mouse
        // selection before a long press changes it, without presenting any UI.
        guard !pollInFlight, pendingInspection == nil, !IsSecureEventInputEnabled(), baselineOnly || canReadSelection,
              NSWorkspace.shared.frontmostApplication?.processIdentifier == expectedPid else { return }
        pollInFlight = true
        let generation = readGeneration
        axQueue.async { [weak self, inspector] in
            let result = inspector.poll(pid: expectedPid, bundleID: bundleID)
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.pollInFlight = false
                defer { self.runDueComparison() }
                let valid = generation == self.readGeneration && self.isEnabled && !IsSecureEventInputEnabled()
                    && (baselineOnly || self.canReadSelection) && self.observedPid == expectedPid
                    && NSWorkspace.shared.frontmostApplication?.processIdentifier == expectedPid
                let decision = self.baseline.acceptPoll(isCurrent: valid, windowAvailable: result.focus.window != nil,
                                                        checkScheduled: self.pendingCheckWork != nil)
                switch decision {
                case .ignore: return
                case .dismiss:
                    if self.lastShown != nil || self.isBarVisible() { self.dismissSelection() }
                case .record, .compare:
                    self.applyPoll(result, baselineOnly: decision == .record)
                }
            }
        }
    }

    private func applyPoll(_ result: SelectionPoll, baselineOnly: Bool) {
        let previous = lastPoll
        let presented = presentedSincePoll
        presentedSincePoll = nil
        lastPoll = result
        updateObservedWebArea(result.focus.webArea)
        guard !baselineOnly else { return }
        let latestFocus = presented?.focus ?? lastShown?.focus ?? previous?.focus
        let changedFocus = latestFocus != nil && latestFocus != result.focus
        let action = OPDSelectionCheck.pollAction(selection: result.selection, previous: previous?.selection,
                                                  presented: presented, focusChanged: changedFocus,
                                                  previousCopy: previous?.copyEnabled, copy: result.copyEnabled)
        switch action {
        case .keep: break
        case .inspect:
            if changedFocus { dismissSelection() }
            evaluateSelection(trigger: "appPoll", fallbackCocoaPt: bestFallbackPointCocoa())
        case .inspectMenu:
            evaluateSelection(trigger: "menuFlip", fallbackCocoaPt: bestFallbackPointCocoa(), allowMenuFallback: true)
        case .dismiss:
            dismissSelection()
        }
    }

    // MARK: - Direct-Touch Hardware Events (GT9966)

    func handleTwoFingerTouchBegan() {
        guard isEnabled else { return }
        if isDraggingHandle() {
            dismissSelection()
            return
        }
        notifyScrollOrGesture()
    }

    func handleSingleFingerVerticalScroll() {
        guard isEnabled, !isDraggingHandle() else { return }
        notifyScrollOrGesture()
    }

    func handleDirectTouchLift(anchorCocoa: NSPoint, dragDist: CGFloat, duration: TimeInterval, wasVerticalScroll: Bool) {
        guard isEnabled, !isDraggingHandle(), AXIsProcessTrusted() else { return }
        let deferred = checkAfterLift
        checkAfterLift = false
        guard !isPointInsideOwnUI(anchorCocoa) else { return }

        let now = ProcessInfo.processInfo.systemUptime
        let rapidMultiTap = (now - lastTouchLiftTime < 0.45)
            && (hypot(anchorCocoa.x - lastTouchLiftPt.x, anchorCocoa.y - lastTouchLiftPt.y) < 48.0)
        lastTouchLiftPt = anchorCocoa
        lastTouchLiftTime = wasVerticalScroll ? 0 : now

        guard let screen = CoordHelper.screenContaining(cocoaPoint: anchorCocoa) else { return }
        if anchorCocoa.y > screen.frame.maxY - 28 { return }
        if wasVerticalScroll && lastShown != nil {
            notifyScrollOrGesture()
            return
        }

        guard let front = NSWorkspace.shared.frontmostApplication, front.processIdentifier == observedPid,
              front.bundleIdentifier != "com.apple.finder" else { return }
        // Safari may issue its only AX notification while a finger is still down.
        guard deferred || OPDSelectionCheck.needsReadOnLift(distance: dragDist, duration: duration,
                                                            rapidTap: rapidMultiTap, scrolled: wasVerticalScroll) else {
            // A local window control can consume the click before the global monitor sees it.
            if lastShown != nil || isBarVisible() { dismissSelection() }
            return
        }
        scheduleComparison()
        let allowPaste = OPDSelectionCheck.allowsPasteOnLift(rapidTap: rapidMultiTap,
                                                             scrolled: wasVerticalScroll, distance: dragDist)
        scheduleCheck(trigger: "touchLift", point: anchorCocoa, delay: deferred ? 0.08 : 0.14,
                      allowEmptyPasteBar: allowPaste, retryDelay: 0.18)
    }

    // MARK: - AX Notification Handler

    private func handleAXSelectionChanged() {
        guard isEnabled, AXIsProcessTrusted(), !isDraggingHandle() else { return }
        // A queued lift already reads the latest selection and has the more precise anchor.
        guard pendingCheckWork == nil else { return }
        scheduleCheck(trigger: "axNotif", point: bestFallbackPointCocoa(), delay: 0.34)
    }

    // MARK: - Pointer Coordinate Helpers

    private func screenPoint(fromGlobalEvent event: NSEvent) -> NSPoint {
        let pt = event.locationInWindow
        if pt.x != 0 || pt.y != 0 {
            return pt
        }
        return NSEvent.mouseLocation
    }

    private func bestFallbackPointCocoa() -> NSPoint {
        let now = ProcessInfo.processInfo.systemUptime
        if let hw = hardwareTouchAnchorProvider?(), hw.point != .zero, now - hw.uptime < 6.0 {
            return hw.point
        }
        if lastEventCocoaPt != .zero && now - lastEventUptime < 4.5 { return lastEventCocoaPt }
        return NSEvent.mouseLocation
    }

    // MARK: - Global Mouse / Trackpad Monitor

    private func handleMouseDown(_ event: NSEvent) {
        if event.cgEvent?.getIntegerValueField(.eventSourceUserData) == OPDTouchConstants.syntheticEventTag { return }
        let loc = screenPoint(fromGlobalEvent: event)
        if isPointInsideOwnUI(loc) || isDraggingHandle() { return }
        dismissSelection()
        guard isEnabled else { return }
        lastEventCocoaPt = loc
        lastEventUptime = ProcessInfo.processInfo.systemUptime
        isPointerDown = true
        pointerDownUptime = lastEventUptime
        downCocoaPt = loc
    }

    private func handleMouseUp(_ event: NSEvent) {
        guard isEnabled, isPointerDown else { return }
        if event.cgEvent?.getIntegerValueField(.eventSourceUserData) == OPDTouchConstants.syntheticEventTag { return }
        isPointerDown = false
        let deferred = checkAfterLift
        checkAfterLift = false
        let loc = screenPoint(fromGlobalEvent: event)
        lastEventCocoaPt = loc
        lastEventUptime = ProcessInfo.processInfo.systemUptime
        if isPointInsideOwnUI(loc) || isDraggingHandle() { return }

        let now = ProcessInfo.processInfo.systemUptime
        let dragDist = hypot(loc.x - downCocoaPt.x, loc.y - downCocoaPt.y)
        let rapidMultiTap = (now - lastUpTime < 0.45) && (hypot(loc.x - lastUpCocoaPt.x, loc.y - lastUpCocoaPt.y) < 44.0)
        let isMultiClick = (event.clickCount >= 2) || rapidMultiTap

        lastUpCocoaPt = loc
        lastUpTime = now

        guard let screen = CoordHelper.screenContaining(cocoaPoint: loc) else { return }
        if loc.y > screen.frame.maxY - 28 { return }

        if let frontID = NSWorkspace.shared.frontmostApplication?.bundleIdentifier,
           Self.shouldIgnoreBundleID(frontID) {
            return
        }

        guard deferred || dragDist >= 8.0 || isMultiClick else { return }
        guard AXIsProcessTrusted() else { return }

        let barPt = NSPoint(
            x: (dragDist >= 8.0) ? (downCocoaPt.x + loc.x) / 2.0 : loc.x,
            y: (dragDist >= 8.0) ? max(downCocoaPt.y, loc.y) : loc.y
        )

        scheduleComparison()
        scheduleCheck(trigger: "mouseUp", point: barPt, delay: 0.12,
                      allowEmptyPasteBar: isMultiClick, retryDelay: 0.16)
    }

    private func evaluateSelection(trigger: String, fallbackCocoaPt: NSPoint,
                                   allowMenuFallback: Bool = false, allowEmptyPasteBar: Bool = false,
                                   retryDelay: TimeInterval? = nil) {
        guard canReadSelection, let app = NSWorkspace.shared.frontmostApplication else { return }
        let pid = app.processIdentifier
        let bundleID = app.bundleIdentifier ?? ""
        guard pid == observedPid, !Self.shouldIgnoreBundleID(bundleID) else { return }
        readGeneration += 1
        let generation = readGeneration
        pendingInspection?.cancel()
        let point = CoordHelper.cocoaToQuartz(fallbackCocoaPt)
        let displays = DisplayGeometry()
        let work = DispatchWorkItem { [weak self, inspector] in
            let snap = inspector.inspect(pid: pid, bundleID: bundleID, atQuartzPoint: point,
                                         allowMenuFallback: allowMenuFallback, displays: displays)
            DispatchQueue.main.async { [weak self] in
                guard let self, self.readGeneration == generation else { return }
                self.pendingInspection = nil
                defer { self.runDueComparison() }
                guard self.canReadSelection, self.observedPid == pid,
                      NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { return }
                self.updateObservedWebArea(snap.focus.webArea)
                switch OPDSelectionCheck.windowRead(available: snap.focus.window != nil, retryDelay: retryDelay) {
                case .ready: break
                case .retry(let delay):
                    self.scheduleCheck(trigger: trigger + "-retry", point: fallbackCocoaPt, delay: delay,
                                       allowEmptyPasteBar: allowEmptyPasteBar)
                    return
                case .dismiss:
                    self.dismissSelection()
                    return
                }

                var anchor = fallbackCocoaPt
                if let frame = snap.windowFrame, frame.width > 120, frame.height > 120,
                   !frame.insetBy(dx: -12, dy: -12).contains(anchor) {
                    anchor = NSPoint(x: frame.midX, y: frame.minY + frame.height * 0.64)
                }
                if snap.hasSelection {
                    self.observeSelectionWindow(snap.focus.window)
                    if trigger == "scrollSettled" {
                        guard let previous = self.lastShown, snap.exactTopCenterCocoa != nil,
                              previous.handleGeometry == nil || snap.handleGeometry != nil,
                              snap.identity?.focus == previous.identity?.focus else {
                            self.dismissSelection()
                            return
                        }
                    } else if let previous = self.lastShown, snap.matches(previous), self.isBarVisible() {
                        return
                    }
                    self.lastShown = snap
                    // Copy can dismiss the toolbar before the next poll sees this selection.
                    let observable = snap.identity.map {
                        sameElement($0.element, snap.focus.focused) || sameElement($0.element, snap.focus.webArea)
                    } ?? false
                    let last = self.lastPoll
                    let baseline = OPDSelectionCheck.pollBaseline(presenting: snap.identity, observable: observable,
                                                                  previous: last?.selection,
                                                                  previousCopy: last?.copyEnabled,
                                                                  inspectedCopy: snap.copyEnabled)
                    self.presentedSincePoll = baseline.presented
                    if last != nil || baseline.copy != nil {
                        self.lastPoll = SelectionPoll(focus: last?.focus ?? snap.focus, selection: baseline.previous,
                                                      copyEnabled: baseline.copy)
                    }
                    self.onSelectionDetected?(snap.exactTopCenterCocoa ?? anchor,
                                              snap.exactTopCenterCocoa != nil, snap)
                    return
                }

                self.lastShown = nil
                let canShowPaste = allowEmptyPasteBar && (snap.isEditable || snap.canPaste)
                    && NSPasteboard.general.string(forType: .string)?.isEmpty == false
                switch OPDSelectionCheck.emptyResult(canShowPaste: canShowPaste, retryDelay: retryDelay) {
                case .paste:
                    self.observeSelectionWindow(snap.focus.window)
                    self.presentedSincePoll = nil
                    self.lastPoll = nil
                    self.onSelectionDetected?(anchor, false, snap)
                case .retry(let delay):
                    self.scheduleCheck(trigger: trigger + "-retry", point: fallbackCocoaPt, delay: delay,
                                       allowEmptyPasteBar: allowEmptyPasteBar)
                case .hideOnly:
                    // Keep the pending comparison alive even when both early reads were empty.
                    self.observeSelectionWindow(nil)
                    self.onDismissRequested?()
                }
            }
        }
        pendingInspection = work
        axQueue.async(execute: work)
    }
}
