// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import ApplicationServices
import Carbon.HIToolbox

// MARK: - Selection Handle Context

enum SelectionHandleBackend {
    case webKit(element: AXUIElement, startMarker: CFTypeRef, endMarker: CFTypeRef)
    case cfRange(element: AXUIElement, location: Int, length: Int)
    case pdfContainer(container: AXUIElement, startNode: AXUIElement, endNode: AXUIElement)

    var owner: AXUIElement {
        switch self {
        case .webKit(let element, _, _), .cfRange(let element, _, _), .pdfContainer(let element, _, _):
            return element
        }
    }
}

struct SelectionHandleGeometry {
    let backend: SelectionHandleBackend
    /// Exact Cocoa-coordinate rect of the first visible selected character (nil if scrolled off-screen)
    let startCaretCocoa: NSRect?
    /// Exact Cocoa-coordinate rect of the last visible selected character (nil if scrolled off-screen)
    let endCaretCocoa: NSRect?
}

// MARK: - HIServices AXTextMarker C Bridges

enum AXTextMarkerBridge {
    private typealias CopyMarkerFn = @convention(c) (CFTypeRef) -> Unmanaged<CFTypeRef>?
    private typealias CreateRangeFn = @convention(c) (CFAllocator?, CFTypeRef, CFTypeRef) -> Unmanaged<CFTypeRef>?

    private static let libHandle = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY)
    private static let copyStartFn: CopyMarkerFn? = {
        guard let sym = dlsym(libHandle, "AXTextMarkerRangeCopyStartMarker") else { return nil }
        return unsafeBitCast(sym, to: CopyMarkerFn.self)
    }()
    private static let copyEndFn: CopyMarkerFn? = {
        guard let sym = dlsym(libHandle, "AXTextMarkerRangeCopyEndMarker") else { return nil }
        return unsafeBitCast(sym, to: CopyMarkerFn.self)
    }()
    private static let createRangeFn: CreateRangeFn? = {
        guard let sym = dlsym(libHandle, "AXTextMarkerRangeCreate") else { return nil }
        return unsafeBitCast(sym, to: CreateRangeFn.self)
    }()

    static func copyStartMarker(of markerRange: CFTypeRef) -> CFTypeRef? {
        copyStartFn?(markerRange)?.takeRetainedValue()
    }

    static func copyEndMarker(of markerRange: CFTypeRef) -> CFTypeRef? {
        copyEndFn?(markerRange)?.takeRetainedValue()
    }

    static func createRange(start: CFTypeRef, end: CFTypeRef) -> CFTypeRef? {
        createRangeFn?(kCFAllocatorDefault, start, end)?.takeRetainedValue()
    }

    static func stringForRange(element: AXUIElement, range: CFTypeRef) -> String? {
        var strRef: CFTypeRef?
        guard AXUIElementCopyParameterizedAttributeValue(element, "AXStringForTextMarkerRange" as CFString, range, &strRef) == .success else {
            return nil
        }
        return strRef as? String
    }

    static func boundsForRange(element: AXUIElement, range: CFTypeRef) -> CGRect? {
        var bRef: CFTypeRef?
        guard AXUIElementCopyParameterizedAttributeValue(element, "AXBoundsForTextMarkerRange" as CFString, range, &bRef) == .success,
              let bv = bRef,
              CFGetTypeID(bv) == AXValueGetTypeID() else {
            return nil
        }
        var rect = CGRect.zero
        guard AXValueGetValue(bv as! AXValue, .cgRect, &rect) else { return nil }
        return rect
    }

    private static func makeRange(element: AXUIElement, a: CFTypeRef, b: CFTypeRef) -> CFTypeRef? {
        // Prefer AXTextMarkerRangeForUnorderedTextMarkers first: proven reliable on BOTH Safari WebKit
        // AND Chromium/Electron (NagiCode, Chrome, VS Code, Obsidian, Discord, etc.)!
        var outRng: CFTypeRef?
        let arr = [a, b] as CFArray
        if AXUIElementCopyParameterizedAttributeValue(element, "AXTextMarkerRangeForUnorderedTextMarkers" as CFString, arr, &outRng) == .success,
           let r = outRng {
            return r
        }
        return createRange(start: a, end: b)
    }

    /// Computes exact single-line Quartz bounding rect of first (isEnd=false) or last (isEnd=true) visible char.
    static func boundsForWebKitCaret(element: AXUIElement, marker: CFTypeRef, isEnd: Bool) -> CGRect? {
        let stepAttr = isEnd ? "AXPreviousTextMarkerForTextMarker" : "AXNextTextMarkerForTextMarker"
        var curr: CFTypeRef = marker

        for _ in 0..<4 {
            var neighbor: CFTypeRef?
            guard AXUIElementCopyParameterizedAttributeValue(element, stepAttr as CFString, curr, &neighbor) == .success,
                  let nb = neighbor else {
                break
            }
            let a = isEnd ? nb : curr
            let b = isEnd ? curr : nb
            if let rng = makeRange(element: element, a: a, b: b) {
                let ch = stringForRange(element: element, range: rng) ?? ""
                let trimmed = ch.trimmingCharacters(in: .newlines)
                if !trimmed.isEmpty {
                    if let rect = boundsForRange(element: element, range: rng),
                       rect.height >= 6 && rect.height <= 72 && rect.width >= 0 && rect.width <= 160 {
                        return rect
                    }
                }
            }
            curr = nb
        }

        if let rng = makeRange(element: element, a: marker, b: marker),
           let rect = boundsForRange(element: element, range: rng),
           rect.height >= 6 && rect.height <= 72 {
            return rect
        }
        return nil
    }

    static func markerAtQuartzPoint(element: AXUIElement, quartzPt: CGPoint) -> CFTypeRef? {
        var pt = quartzPt
        guard let ptVal = AXValueCreate(.cgPoint, &pt) else { return nil }
        var outMarker: CFTypeRef?
        guard AXUIElementCopyParameterizedAttributeValue(element, "AXTextMarkerForPosition" as CFString, ptVal, &outMarker) == .success else {
            return nil
        }
        return outMarker
    }

    static func setWebKitSelection(element: AXUIElement, markerA: CFTypeRef, markerB: CFTypeRef, operation: Operation) -> Bool {
        var outRange: CFTypeRef?
        let arr = [markerA, markerB] as CFArray
        let rErr = AXUIElementCopyParameterizedAttributeValue(element, "AXTextMarkerRangeForUnorderedTextMarkers" as CFString, arr, &outRange)
        let finalRange: CFTypeRef? = (rErr == .success && outRange != nil) ? outRange : createRange(start: markerA, end: markerB)
        guard let rangeRef = finalRange, OPDSelectionCheck.mayWrite(operation, secure: IsSecureEventInputEnabled()) else { return false }
        return AXUIElementSetAttributeValue(element, "AXSelectedTextMarkerRange" as CFString, rangeRef) == .success
    }

    static func webKitSelectionLength(element: AXUIElement) -> Int? {
        var mr: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, "AXSelectedTextMarkerRange" as CFString, &mr) == .success,
              let markerRange = mr else { return nil }
        return stringForRange(element: element, range: markerRange)?.utf16.count
    }

    static func webKitStatus(element: AXUIElement, displays: DisplayGeometry) -> (selected: Bool, geometry: SelectionHandleGeometry?) {
        var mr: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, "AXSelectedTextMarkerRange" as CFString, &mr) == .success,
              let markerRange = mr,
              let text = stringForRange(element: element, range: markerRange),
              !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return (false, nil) }
        return (true, webKitGeometry(element: element, markerRange: markerRange, displays: displays))
    }

    static func webKitGeometry(element: AXUIElement, markerRange: CFTypeRef, displays: DisplayGeometry) -> SelectionHandleGeometry? {

        guard let sm = copyStartMarker(of: markerRange),
              let em = copyEndMarker(of: markerRange) else {
            return nil
        }

        let cStart = boundsForWebKitCaret(element: element, marker: sm, isEnd: false).flatMap { validatedCaretCocoa($0, displays: displays) }
        let cEnd = boundsForWebKitCaret(element: element, marker: em, isEnd: true).flatMap { validatedCaretCocoa($0, displays: displays) }

        // Require at least one endpoint visible on screen (supports partially scrolled long paragraphs!)
        guard cStart != nil || cEnd != nil else { return nil }

        return SelectionHandleGeometry(
            backend: .webKit(element: element, startMarker: sm, endMarker: em),
            startCaretCocoa: cStart,
            endCaretCocoa: cEnd
        )
    }

    static func rangeAtQuartzPoint(element: AXUIElement, quartzPt: CGPoint) -> CFRange? {
        var pt = quartzPt
        guard let ptVal = AXValueCreate(.cgPoint, &pt) else { return nil }
        var outRange: CFTypeRef?
        guard AXUIElementCopyParameterizedAttributeValue(element, kAXRangeForPositionParameterizedAttribute as CFString, ptVal, &outRange) == .success,
              let rv = outRange,
              CFGetTypeID(rv) == AXValueGetTypeID() else {
            return nil
        }
        var range = CFRange(location: 0, length: 0)
        guard AXValueGetValue(rv as! AXValue, .cfRange, &range) else { return nil }
        return range
    }

    static func setCFRangeSelection(element: AXUIElement, location: Int, length: Int) -> Bool {
        var r = CFRange(location: max(0, location), length: max(1, length))
        guard let val = AXValueCreate(.cfRange, &r) else { return false }
        return AXUIElementSetAttributeValue(element, kAXSelectedTextRangeAttribute as CFString, val) == .success
    }

    static func selectedRange(element: AXUIElement, allowEmpty: Bool = false) -> CFRange? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, kAXSelectedTextRangeAttribute as CFString, &ref) == .success,
              let value = ref, CFGetTypeID(value) == AXValueGetTypeID() else { return nil }
        var range = CFRange(location: 0, length: 0)
        guard AXValueGetValue(value as! AXValue, .cfRange, &range),
              range.location >= 0, range.length >= (allowEmpty ? 0 : 1), range.location <= Int.max - range.length else { return nil }
        return range
    }

    static func cfRangeStatus(element: AXUIElement, displays: DisplayGeometry) -> (selected: Bool, geometry: SelectionHandleGeometry?) {
        guard let range = selectedRange(element: element) else { return (false, nil) }
        return (true, cfRangeGeometry(element: element, range: range, displays: displays))
    }

    static func cfRangeGeometry(element: AXUIElement, range selRange: CFRange, displays: DisplayGeometry) -> SelectionHandleGeometry? {

        var firstChar = CFRange(location: selRange.location, length: 1)
        var lastChar = CFRange(location: selRange.location + selRange.length - 1, length: 1)
        guard let v1 = AXValueCreate(.cfRange, &firstChar),
              let v2 = AXValueCreate(.cfRange, &lastChar) else { return nil }

        var b1: CFTypeRef?
        var b2: CFTypeRef?
        var c1: NSRect?
        var c2: NSRect?

        if AXUIElementCopyParameterizedAttributeValue(element, kAXBoundsForRangeParameterizedAttribute as CFString, v1, &b1) == .success,
           let bv1 = b1, CFGetTypeID(bv1) == AXValueGetTypeID() {
            var q1 = CGRect.zero
            if AXValueGetValue(bv1 as! AXValue, .cgRect, &q1) {
                c1 = validatedCaretCocoa(q1, displays: displays)
            }
        }
        if AXUIElementCopyParameterizedAttributeValue(element, kAXBoundsForRangeParameterizedAttribute as CFString, v2, &b2) == .success,
           let bv2 = b2, CFGetTypeID(bv2) == AXValueGetTypeID() {
            var q2 = CGRect.zero
            if AXValueGetValue(bv2 as! AXValue, .cgRect, &q2) {
                c2 = validatedCaretCocoa(q2, displays: displays)
            }
        }

        guard c1 != nil || c2 != nil else { return nil }

        return SelectionHandleGeometry(
            backend: .cfRange(element: element, location: selRange.location, length: selRange.length),
            startCaretCocoa: c1,
            endCaretCocoa: c2
        )
    }

    static func validatedCaretCocoa(_ qRect: CGRect, displays: DisplayGeometry) -> NSRect? {
        guard qRect.height >= 6, qRect.height <= 72, qRect.width >= 0, qRect.width <= 160 else { return nil }
        return displays.visibleRect(qRect)
    }

    // MARK: - Preview / PDFKit Document Container Support (AXSharedDocumentContainer -> AXPage -> AXStaticText)

    static func isPDFDocumentContainer(_ element: AXUIElement) -> Bool {
        var subRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(element, kAXSubroleAttribute as CFString, &subRef) == .success,
           (subRef as? String) == "AXSharedDocumentContainer" {
            return true
        }
        var vcRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(element, kAXVisibleChildrenAttribute as CFString, &vcRef) == .success,
           let pages = vcRef as? [AXUIElement], let first = pages.first {
            var rRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(first, kAXRoleAttribute as CFString, &rRef) == .success,
               (rRef as? String) == "AXPage" {
                return true
            }
        }
        return false
    }

    static func pdfSelectionText(container: AXUIElement) -> String? {
        var val: CFTypeRef?
        guard AXUIElementCopyAttributeValue(container, kAXSelectedTextAttribute as CFString, &val) == .success,
              let s = val as? String else { return nil }
        return s
    }

    private static func pdfCaretRect(element: AXUIElement, range: CFRange, isEnd: Bool, displays: DisplayGeometry) -> NSRect? {
        guard range.location >= 0, range.length > 0, range.location < 1_000_000, range.length < 1_000_000 else {
            return nil
        }
        let maxSteps = min(range.length, 4)
        for step in 0..<maxSteps {
            let idx = isEnd ? (range.location + range.length - 1 - step) : (range.location + step)
            var single = CFRange(location: idx, length: 1)
            guard let rangeVal = AXValueCreate(.cfRange, &single) else { continue }
            var strRef: CFTypeRef?
            if AXUIElementCopyParameterizedAttributeValue(element, kAXStringForRangeParameterizedAttribute as CFString, rangeVal, &strRef) == .success,
               let ch = strRef as? String,
               ch.trimmingCharacters(in: .newlines).isEmpty,
               step + 1 < maxSteps {
                continue
            }
            var bRef: CFTypeRef?
            if AXUIElementCopyParameterizedAttributeValue(element, kAXBoundsForRangeParameterizedAttribute as CFString, rangeVal, &bRef) == .success,
               let bv = bRef, CFGetTypeID(bv) == AXValueGetTypeID() {
                var qRect = CGRect.zero
                if AXValueGetValue(bv as! AXValue, .cgRect, &qRect),
                   let caret = validatedCaretCocoa(qRect, displays: displays) {
                    return caret
                }
            }
        }
        return nil
    }

    private static func validPDFSelectedRange(of element: AXUIElement) -> CFRange? {
        guard let range = selectedRange(element: element),
              range.location < 1_000_000, range.length < 1_000_000 else { return nil }
        return range
    }

    static func pdfContainerGeometry(container: AXUIElement, displays: DisplayGeometry) -> SelectionHandleGeometry? {
        var vcRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(container, kAXVisibleChildrenAttribute as CFString, &vcRef) == .success,
              let pages = vcRef as? [AXUIElement], !pages.isEmpty else {
            return nil
        }

        // Forward reading-order DFS across visible PDF pages, stopping at top-level AXStaticText blocks
        var stack = Array(pages.reversed())
        var visited = 0
        let deadline = ProcessInfo.processInfo.systemUptime + 0.12
        var firstMatch: (element: AXUIElement, range: CFRange)?
        var lastMatch: (element: AXUIElement, range: CFRange)?

        while !stack.isEmpty && visited < 800 && ProcessInfo.processInfo.systemUptime < deadline {
            let cur = stack.removeLast()
            visited += 1
            var roleRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(cur, kAXRoleAttribute as CFString, &roleRef) == .success,
                  let role = roleRef as? String else { continue }
            if role == "AXStaticText" {
                if let r = validPDFSelectedRange(of: cur) {
                    if firstMatch == nil { firstMatch = (cur, r) }
                    lastMatch = (cur, r)
                }
                continue
            }
            var kidsRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(cur, kAXChildrenAttribute as CFString, &kidsRef) == .success,
               let kids = kidsRef as? [AXUIElement], !kids.isEmpty {
                for k in kids.reversed() { stack.append(k) }
            }
        }

        guard let first = firstMatch, let last = lastMatch else { return nil }
        let startCaret = pdfCaretRect(element: first.element, range: first.range, isEnd: false, displays: displays)
        let endCaret = pdfCaretRect(element: last.element, range: last.range, isEnd: true, displays: displays)
        guard startCaret != nil || endCaret != nil else { return nil }

        return SelectionHandleGeometry(
            backend: .pdfContainer(container: container, startNode: first.element, endNode: last.element),
            startCaretCocoa: startCaret,
            endCaretCocoa: endCaret
        )
    }
}

// MARK: - Pure Click-Through Visual Lollipop View

private final class LollipopVisualView: NSView {
    let isStartHandle: Bool
    var stemHeight: CGFloat = 18 {
        didSet { needsDisplay = true }
    }
    var isActive: Bool = false {
        didSet {
            if oldValue != isActive { needsDisplay = true }
        }
    }

    private let dotDiameter: CGFloat = 11.5
    private let stemWidth: CGFloat = 2.4

    init(frame: NSRect, isStartHandle: Bool) {
        self.isStartHandle = isStartHandle
        super.init(frame: frame)
        self.wantsLayer = true
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    var stemLocalX: CGFloat {
        isStartHandle ? (bounds.width - 8.5) : 8.5
    }

    var stemMidLocalPoint: NSPoint {
        let h = max(14, min(stemHeight, bounds.height - dotDiameter - 12))
        if isStartHandle {
            let stemTop = bounds.midY + h / 2 - 2
            let stemBottom = stemTop - h
            return NSPoint(x: stemLocalX, y: (stemTop + stemBottom) / 2)
        } else {
            let stemBottom = bounds.midY - h / 2 + 2
            let stemTop = stemBottom + h
            return NSPoint(x: stemLocalX, y: (stemTop + stemBottom) / 2)
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        let blue = NSColor.systemBlue
        let cx = stemLocalX
        let h = max(14, min(stemHeight, bounds.height - dotDiameter - 12))
        let scale: CGFloat = isActive ? 1.18 : 1.0
        let drawDotD = dotDiameter * scale
        let drawDotR = drawDotD / 2

        let stemRect: NSRect
        let dotRect: NSRect

        if isStartHandle {
            let stemTop = bounds.midY + h / 2 - 2
            let stemBottom = stemTop - h
            stemRect = NSRect(x: cx - stemWidth / 2, y: stemBottom, width: stemWidth, height: h)
            dotRect = NSRect(x: cx - drawDotR, y: stemTop - 1.5, width: drawDotD, height: drawDotD)
        } else {
            let stemBottom = bounds.midY - h / 2 + 2
            stemRect = NSRect(x: cx - stemWidth / 2, y: stemBottom, width: stemWidth, height: h)
            dotRect = NSRect(x: cx - drawDotR, y: stemBottom - drawDotD + 1.5, width: drawDotD, height: drawDotD)
        }

        NSGraphicsContext.saveGraphicsState()
        let shadow = NSShadow()
        shadow.shadowColor = NSColor.black.withAlphaComponent(0.22)
        shadow.shadowBlurRadius = 3
        shadow.shadowOffset = NSSize(width: 0, height: -1)
        shadow.set()

        blue.setFill()
        NSBezierPath(roundedRect: stemRect, xRadius: stemWidth / 2, yRadius: stemWidth / 2).fill()
        NSBezierPath(ovalIn: dotRect).fill()
        NSGraphicsContext.restoreGraphicsState()

        NSColor.white.withAlphaComponent(0.80).setStroke()
        let ring = NSBezierPath(ovalIn: dotRect.insetBy(dx: -0.4, dy: -0.4))
        ring.lineWidth = 0.85
        ring.stroke()
    }
}

// MARK: - Frozen Touch-Capture View

private final class LollipopTouchCaptureView: NSView {
    let isStartHandle: Bool
    var stemMidLocalProvider: () -> NSPoint = { .zero }

    var onDragBegan: (() -> Void)?
    var onDragMoved: ((NSPoint) -> Void)?
    var onDragEnded: (() -> Void)?
    var onDragCancelled: (() -> Void)?

    private var isDragging = false
    private var hasExceededDeadzone = false
    private var lastDeliveredTarget: NSPoint?
    private var lastUpdateTime: TimeInterval = 0
    private var lastDirectTouchTime: TimeInterval = 0
    private var activeTouchID: (any NSObjectProtocol & NSCopying)?

    private var dragStartFingerCocoa: NSPoint = .zero
    private var dragStartCaretCocoa: NSPoint = .zero

    init(frame: NSRect, isStartHandle: Bool) {
        self.isStartHandle = isStartHandle
        super.init(frame: frame)
        self.allowedTouchTypes = [.direct]
        self.wantsLayer = true
        self.layer?.backgroundColor = NSColor.clear.cgColor
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    private func screenPointForFrozenLocal(_ localPt: NSPoint) -> NSPoint {
        guard let win = window else { return NSEvent.mouseLocation }
        return win.convertPoint(toScreen: convert(localPt, to: nil))
    }

    private func beginDrag(fingerScreenCocoa: NSPoint) {
        guard window?.isVisible == true else { return }
        let localCaret = stemMidLocalProvider()
        dragStartCaretCocoa = screenPointForFrozenLocal(localCaret)
        dragStartFingerCocoa = fingerScreenCocoa
        hasExceededDeadzone = false
        lastDeliveredTarget = nil
        lastUpdateTime = 0
        isDragging = true
        onDragBegan?()
    }

    private func updateDrag(fingerScreenCocoa: NSPoint, final: Bool = false) {
        guard isDragging else { return }
        let dx = fingerScreenCocoa.x - dragStartFingerCocoa.x
        let dy = fingerScreenCocoa.y - dragStartFingerCocoa.y
        if !hasExceededDeadzone {
            if hypot(dx, dy) < 5.0 { return }
            hasExceededDeadzone = true
        }
        let targetCaret = NSPoint(x: dragStartCaretCocoa.x + dx, y: dragStartCaretCocoa.y + dy)
        let now = ProcessInfo.processInfo.systemUptime
        guard final || now - lastUpdateTime >= 0.028 else { return }
        guard targetCaret != lastDeliveredTarget else { return }
        lastUpdateTime = now
        lastDeliveredTarget = targetCaret
        onDragMoved?(targetCaret)
    }

    func cancelDrag() {
        activeTouchID = nil
        isDragging = false
        hasExceededDeadzone = false
    }

    private func interruptDrag() {
        lastDirectTouchTime = ProcessInfo.processInfo.systemUptime
        cancelDrag()
        onDragCancelled?()
    }

    private func finishDrag() {
        guard isDragging else { return }
        isDragging = false
        hasExceededDeadzone = false
        onDragEnded?()
    }

    override func touchesBegan(with event: NSEvent) {
        if event.touches(matching: .touching, in: nil).count >= 2 {
            interruptDrag()
            return
        }
        guard let t = event.touches(matching: .began, in: self).first else { return }
        lastDirectTouchTime = ProcessInfo.processInfo.systemUptime
        activeTouchID = t.identity
        beginDrag(fingerScreenCocoa: screenPointForFrozenLocal(t.location(in: self)))
    }

    override func touchesMoved(with event: NSEvent) {
        if event.touches(matching: .touching, in: nil).count >= 2 {
            interruptDrag()
            return
        }
        guard let id = activeTouchID,
              let t = event.touches(matching: .moved, in: self).first(where: { $0.identity.isEqual(id) }) else { return }
        lastDirectTouchTime = ProcessInfo.processInfo.systemUptime
        updateDrag(fingerScreenCocoa: screenPointForFrozenLocal(t.location(in: self)))
    }

    override func touchesEnded(with event: NSEvent) {
        guard let id = activeTouchID,
              let touch = event.touches(matching: .ended, in: self).first(where: { $0.identity.isEqual(id) }) else { return }
        activeTouchID = nil
        lastDirectTouchTime = ProcessInfo.processInfo.systemUptime
        updateDrag(fingerScreenCocoa: screenPointForFrozenLocal(touch.location(in: self)), final: true)
        finishDrag()
    }

    override func touchesCancelled(with event: NSEvent) {
        interruptDrag()
    }

    override func mouseDown(with event: NSEvent) {
        if event.cgEvent?.getIntegerValueField(.eventSourceUserData) == OPDTouchConstants.syntheticEventTag { return }
        if ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 { return }
        beginDrag(fingerScreenCocoa: NSEvent.mouseLocation)
    }

    override func mouseDragged(with event: NSEvent) {
        if event.cgEvent?.getIntegerValueField(.eventSourceUserData) == OPDTouchConstants.syntheticEventTag { return }
        if ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 { return }
        updateDrag(fingerScreenCocoa: NSEvent.mouseLocation)
    }

    override func mouseUp(with event: NSEvent) {
        if event.cgEvent?.getIntegerValueField(.eventSourceUserData) == OPDTouchConstants.syntheticEventTag { return }
        if activeTouchID != nil || ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 { return }
        let location = window?.convertPoint(toScreen: event.locationInWindow) ?? NSEvent.mouseLocation
        updateDrag(fingerScreenCocoa: location, final: true)
        finishDrag()
    }
}

// MARK: - Selection Handles Controller

final class SelectionHandlesController {
    private let panelWidth: CGFloat = 44
    private let panelHeight: CGFloat = 58

    private let leftVisualPanel: OPDTouchOverlayPanel
    private let rightVisualPanel: OPDTouchOverlayPanel
    private let leftVisualView: LollipopVisualView
    private let rightVisualView: LollipopVisualView

    private let leftTouchPanel: OPDTouchOverlayPanel
    private let rightTouchPanel: OPDTouchOverlayPanel
    private let leftTouchView: LollipopTouchCaptureView
    private let rightTouchView: LollipopTouchCaptureView

    private var currentBackend: SelectionHandleBackend?
    private var selectionTarget: (pid: pid_t, window: AXUIElement)?
    private var shownStartCaret: NSRect?
    private var shownEndCaret: NSRect?

    private let handleQueue = DispatchQueue(label: "org.unixnu.OPDTouchControl.handles", qos: .userInitiated)
    private var dragBackend: SelectionHandleBackend?
    private var dragPid: pid_t?
    private var dragGeneration = 0
    private var pendingMove: BlockOperation?
    private var dragEnding = false
    private var pendingTarget: NSPoint?
    private var dragAnchorOppositeQuartzPt: CGPoint?
    private var isSyntheticMouseDragging = false
    private var isSyntheticShiftDrag = false
    private var lastSyntheticDragQuartzPt: CGPoint?
    private var draggedHandleIsStart = false
    private(set) var isDragging = false

    var onDragStarted: (() -> Void)?
    var onSyntheticPointerMove: (() -> Void)?
    var onDragFinished: ((NSPoint) -> Void)?
    var onDragCancelled: (() -> Void)?
    /// Fired when scrolling begins: hide the toolbar until the next settled read.
    var onScrollStarted: (() -> Void)?
    var isVisible: Bool { leftVisualPanel.isVisible || rightVisualPanel.isVisible }

    init() {
        let r = NSRect(x: 0, y: 0, width: panelWidth, height: panelHeight)

        leftVisualPanel = OPDTouchOverlayPanel(contentRect: r)
        leftVisualPanel.hasShadow = false
        leftVisualPanel.ignoresMouseEvents = true
        leftVisualView = LollipopVisualView(frame: r, isStartHandle: true)
        leftVisualPanel.contentView = leftVisualView

        rightVisualPanel = OPDTouchOverlayPanel(contentRect: r)
        rightVisualPanel.hasShadow = false
        rightVisualPanel.ignoresMouseEvents = true
        rightVisualView = LollipopVisualView(frame: r, isStartHandle: false)
        rightVisualPanel.contentView = rightVisualView

        leftTouchPanel = OPDTouchOverlayPanel(contentRect: r)
        leftTouchPanel.hasShadow = false
        leftTouchView = LollipopTouchCaptureView(frame: r, isStartHandle: true)
        leftTouchPanel.contentView = leftTouchView

        rightTouchPanel = OPDTouchOverlayPanel(contentRect: r)
        rightTouchPanel.hasShadow = false
        rightTouchView = LollipopTouchCaptureView(frame: r, isStartHandle: false)
        rightTouchPanel.contentView = rightTouchView

        leftTouchView.stemMidLocalProvider = { [weak leftVisualView] in leftVisualView?.stemMidLocalPoint ?? .zero }
        rightTouchView.stemMidLocalProvider = { [weak rightVisualView] in rightVisualView?.stemMidLocalPoint ?? .zero }

        let scrollInterrupt: () -> Void = { [weak self] in
            self?.onScrollStarted?()
        }
        leftTouchPanel.onScrollOrGestureInterrupt = scrollInterrupt
        rightTouchPanel.onScrollOrGestureInterrupt = scrollInterrupt

        wireHandle(touchView: leftTouchView, visualView: leftVisualView, isStart: true)
        wireHandle(touchView: rightTouchView, visualView: rightVisualView, isStart: false)
    }

    private func wireHandle(touchView: LollipopTouchCaptureView, visualView: LollipopVisualView, isStart: Bool) {
        touchView.onDragCancelled = { [weak self] in self?.onDragCancelled?() }
        touchView.onDragBegan = { [weak self] in
            guard let self else { return }
            self.resetDrag()
            self.isDragging = true
            self.draggedHandleIsStart = isStart
            self.dragBackend = self.currentBackend
            self.dragPid = self.selectionTarget?.pid
            visualView.isActive = true

            // Keep the opposite endpoint fixed throughout the gesture.
            if let rect = isStart ? self.shownEndCaret : self.shownStartCaret {
                let x = isStart ? max(rect.minX, rect.maxX - 0.5) : min(rect.maxX, rect.minX + 0.5)
                var anchor = NSPoint(x: x, y: rect.midY)
                let active = isStart ? self.leftTouchPanel : self.rightTouchPanel
                if active.frame.contains(anchor) {
                    anchor.x = isStart ? active.frame.maxX + 1.5 : active.frame.minX - 1.5
                }
                self.dragAnchorOppositeQuartzPt = CoordHelper.cocoaToQuartz(anchor)
            }

            let opposite = isStart ? self.rightTouchPanel : self.leftTouchPanel
            opposite.ignoresMouseEvents = true
            self.onDragStarted?()
        }
        touchView.onDragMoved = { [weak self] target in
            self?.enqueueDrag(target)
        }
        touchView.onDragEnded = { [weak self] in
            guard let self, self.isDragging, self.draggedHandleIsStart == isStart else { return }
            self.dragEnding = true
            self.processNextDrag()
        }
    }

    private func resetDrag(pointerTakeover: Bool = false) {
        dragGeneration += 1
        pendingMove?.cancel()
        pendingMove = nil
        finishSyntheticMouseDragIfNeeded(pointerTakeover: pointerTakeover)
        dragBackend = nil
        dragPid = nil
        dragAnchorOppositeQuartzPt = nil
        dragEnding = false
        pendingTarget = nil
        isDragging = false
        leftVisualView.isActive = false
        rightVisualView.isActive = false
    }

    private func finishDrag() {
        let synthetic = isSyntheticMouseDragging
        resetDrag()
        let generation = dragGeneration
        let restorePanels = { [weak self] in
            guard let self, generation == self.dragGeneration else { return }
            for (touch, visual) in [(self.leftTouchPanel, self.leftVisualPanel), (self.rightTouchPanel, self.rightVisualPanel)] {
                touch.ignoresMouseEvents = false
                if visual.isVisible {
                    touch.setFrame(visual.frame, display: false)
                } else {
                    touch.orderOut(nil)
                }
            }
        }
        if synthetic {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.04, execute: restorePanels)
        } else {
            restorePanels()
        }
        onDragFinished?(bestMidTopFromVisiblePanels())
    }

    private func bestMidTopFromVisiblePanels() -> NSPoint {
        if leftVisualPanel.isVisible && rightVisualPanel.isVisible {
            let midX = (leftVisualPanel.frame.midX + rightVisualPanel.frame.midX) / 2
            let topY = max(leftVisualPanel.frame.maxY, rightVisualPanel.frame.maxY) - 10
            return NSPoint(x: midX, y: topY)
        } else if leftVisualPanel.isVisible {
            return NSPoint(x: leftVisualPanel.frame.midX + 40, y: leftVisualPanel.frame.maxY - 10)
        } else if rightVisualPanel.isVisible {
            return NSPoint(x: rightVisualPanel.frame.midX - 40, y: rightVisualPanel.frame.maxY - 10)
        }
        return NSEvent.mouseLocation
    }

    func show(geometry: SelectionHandleGeometry, pid: pid_t, window: AXUIElement) {
        selectionTarget = (pid, window)
        currentBackend = geometry.backend
        shownStartCaret = geometry.startCaretCocoa
        shownEndCaret = geometry.endCaretCocoa

        applyPair(caretRect: geometry.startCaretCocoa, isStart: true, syncTouchPanel: !isDragging)
        applyPair(caretRect: geometry.endCaretCocoa, isStart: false, syncTouchPanel: !isDragging)
    }

    private func applyPair(caretRect: NSRect?, isStart: Bool, syncTouchPanel: Bool) {
        let visualView = isStart ? leftVisualView : rightVisualView
        let visualPanel = isStart ? leftVisualPanel : rightVisualPanel
        let touchPanel = isStart ? leftTouchPanel : rightTouchPanel

        guard let rect = caretRect else {
            visualPanel.orderOut(nil)
            if syncTouchPanel { touchPanel.orderOut(nil) }
            return
        }

        let stemH = max(14, min(rect.height, 34))
        visualView.stemHeight = stemH

        let anchorX = isStart ? rect.minX : rect.maxX
        let anchorMidY = rect.midY
        let stemLocalMid = visualView.stemMidLocalPoint

        let frame = NSRect(
            x: round(anchorX - stemLocalMid.x),
            y: round(anchorMidY - stemLocalMid.y),
            width: panelWidth,
            height: panelHeight
        )
        visualPanel.setFrame(frame, display: true)
        visualPanel.alphaValue = 1
        visualPanel.orderFrontRegardless()

        if syncTouchPanel {
            touchPanel.setFrame(frame, display: false)
            touchPanel.alphaValue = 1
            touchPanel.orderFrontRegardless()
        }
    }

    // Coalesce moves while the AX server is busy. Release drains the last point before mouseUp.
    private func enqueueDrag(_ target: NSPoint) {
        guard isDragging, !dragEnding else { return }
        pendingTarget = target
        processNextDrag()
    }

    private func processNextDrag() {
        guard pendingMove == nil, isCurrentDrag(dragGeneration) else { return }
        guard let target = pendingTarget else {
            if dragEnding { finishDrag() }
            return
        }
        pendingTarget = nil
        guard let backend = dragBackend else {
            if dragEnding { finishDrag() }
            return
        }
        let isStart = draggedHandleIsStart
        let point = CoordHelper.cocoaToQuartz(target)
        if isSyntheticMouseDragging {
            continueSyntheticMouseDrag(toQuartzPt: point)
            showApproximateCaret(at: target, isStart: isStart)
            if dragEnding { finishDrag() }
            return
        }

        let anchor = dragAnchorOppositeQuartzPt
        let selection = selectionTarget
        let displays = DisplayGeometry()
        let generation = dragGeneration
        let move = BlockOperation()
        pendingMove = move
        move.addExecutionBlock { [weak self, weak move] in
            guard let move, !move.isCancelled else { return }
            let result = Self.moveEndpoint(backend: backend, isStart: isStart, point: point,
                                           target: target, displays: displays, operation: move) {
                guard let selection, !move.isCancelled else { return false }
                return OPDSelectionCheck.canStartDrag(anchor: anchor) { press in
                    Self.ownsPress(at: press, pid: selection.pid, window: selection.window, owner: backend.owner)
                }
            }
            DispatchQueue.main.async { [weak self] in
                guard let self, self.isCurrentDrag(generation) else { return }
                switch result {
                case .updated(let geometry):
                    if let geometry { self.applyDragGeometry(geometry) }
                case .fallback(let shift, let needsClick):
                    self.requestSyntheticDrag(at: target, generation: generation, backend: backend,
                                              shift: shift, needsClick: needsClick)
                    return
                case .ignored:
                    break
                }
                self.pendingMove = nil
                self.processNextDrag()
            }
        }
        handleQueue.async { move.start() }
    }

    private func isCurrentDrag(_ generation: Int) -> Bool {
        guard generation == dragGeneration, isDragging else { return false }
        guard !IsSecureEventInputEnabled(), let dragPid, NSWorkspace.shared.frontmostApplication?.processIdentifier == dragPid else {
            hide()
            return false
        }
        return true
    }

    private enum DragResult {
        case updated(SelectionHandleGeometry?)
        case fallback(shift: Bool, needsClick: Bool)
        case ignored
    }

    private static func moveEndpoint(backend: SelectionHandleBackend, isStart: Bool, point: CGPoint,
                                     target: NSPoint, displays: DisplayGeometry, operation: Operation,
                                     canSynthesize: () -> Bool) -> DragResult {
        switch backend {
        case .webKit(let element, let start, let end):
            let anchor = isStart ? end : start
            if let marker = AXTextMarkerBridge.markerAtQuartzPoint(element: element, quartzPt: point) {
                if let rect = AXTextMarkerBridge.boundsForWebKitCaret(element: element, marker: marker, isEnd: !isStart),
                   let caret = AXTextMarkerBridge.validatedCaretCocoa(rect, displays: displays),
                   abs(caret.midX - target.x) > 150 || abs(caret.midY - target.y) > 85 {
                    return .ignored
                }
                guard !operation.isCancelled, !IsSecureEventInputEnabled() else { return .ignored }
                if AXTextMarkerBridge.setWebKitSelection(element: element, markerA: marker, markerB: anchor, operation: operation) {
                    return .updated(AXTextMarkerBridge.webKitStatus(element: element, displays: displays).geometry)
                }
            }
            if isAnchorInsideLink(element: element, marker: anchor) {
                return .fallback(shift: true, needsClick: false)
            }
            // Chromium must collapse the old highlight before a drag, or it starts HTML drag-and-drop.
            guard canSynthesize(), !operation.isCancelled, !IsSecureEventInputEnabled() else { return .ignored }
            let collapsed = AXTextMarkerBridge.setWebKitSelection(element: element, markerA: anchor, markerB: anchor, operation: operation)
                && OPDSelectionCheck.confirmsEmpty(AXTextMarkerBridge.webKitSelectionLength(element: element))
            return .fallback(shift: false, needsClick: !collapsed)

        case .cfRange(let element, let location, let length):
            let anchor = isStart ? location + length : location
            if let hit = AXTextMarkerBridge.rangeAtQuartzPoint(element: element, quartzPt: point),
               hit.location >= 0, hit.location < 1_000_000, hit.length < 1_000_000 {
                let lo = min(anchor, hit.location)
                let newLength = max(1, max(anchor, hit.location) - lo)
                guard !operation.isCancelled, !IsSecureEventInputEnabled() else { return .ignored }
                if AXTextMarkerBridge.setCFRangeSelection(element: element, location: lo, length: newLength) {
                    return .updated(AXTextMarkerBridge.cfRangeStatus(element: element, displays: displays).geometry)
                }
            }
            guard canSynthesize() else { return .ignored }
            return .fallback(shift: false, needsClick: true)

        case .pdfContainer(let container, let startNode, _):
            // Verify the opposite endpoint before collapsing the user's selection.
            guard canSynthesize(), !operation.isCancelled, !IsSecureEventInputEnabled() else { return .ignored }
            // Preview PDFKit selections can span multiple AXStaticText blocks/table cells, and AXRangeForPosition returns garbage length.
            // Collapse cleanly via AXSelectedTextRange=(0,0) first, then drag natively across any number of lines/cells!
            var collapsed = false
            var empty = CFRange(location: 0, length: 0)
            if let val = AXValueCreate(.cfRange, &empty),
               AXUIElementSetAttributeValue(startNode, kAXSelectedTextRangeAttribute as CFString, val) == .success {
                collapsed = OPDSelectionCheck.confirmsEmpty(AXTextMarkerBridge.pdfSelectionText(container: container)?.utf16.count)
            }
            return .fallback(shift: false, needsClick: !collapsed)
        }
    }

    private func applyDragGeometry(_ geometry: SelectionHandleGeometry) {
        currentBackend = geometry.backend
        shownStartCaret = geometry.startCaretCocoa
        shownEndCaret = geometry.endCaretCocoa
        applyPair(caretRect: shownStartCaret, isStart: true, syncTouchPanel: false)
        applyPair(caretRect: shownEndCaret, isStart: false, syncTouchPanel: false)
    }

    // MARK: - Chromium / Electron Synthetic Mouse-Drag Handle Fallback

    /// Checks whether the anchor text marker lies inside an AXLink (so we avoid clicking links during clear-click).
    private static func isAnchorInsideLink(element: AXUIElement, marker: CFTypeRef) -> Bool {
        var elemRef: CFTypeRef?
        guard AXUIElementCopyParameterizedAttributeValue(element, "AXUIElementForTextMarker" as CFString, marker, &elemRef) == .success,
              let el = elemRef, CFGetTypeID(el) == AXUIElementGetTypeID() else {
            return false
        }
        var cur = el as! AXUIElement
        for _ in 0..<4 {
            var roleRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(cur, kAXRoleAttribute as CFString, &roleRef) == .success,
               (roleRef as? String) == "AXLink" {
                return true
            }
            var parentRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(cur, kAXParentAttribute as CFString, &parentRef) == .success,
                  let p = parentRef, CFGetTypeID(p) == AXUIElementGetTypeID() else { break }
            cur = p as! AXUIElement
        }
        return false
    }

    private func mouseEvent(_ type: CGEventType, at point: CGPoint, shift: Bool = false) -> CGEvent? {
        guard let source = CGEventSource(stateID: .privateState),
              let event = CGEvent(mouseEventSource: source, mouseType: type,
                                  mouseCursorPosition: point, mouseButton: .left) else { return nil }
        if type != .mouseMoved { event.setIntegerValueField(.mouseEventClickState, value: 1) }
        event.flags = shift ? .maskShift : []
        event.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
        return event
    }

    // A different window can cover the anchor while the original app stays active.
    // Hit-test the system-wide surface before each press, including after collapse.
    private static func ownsPress(at point: CGPoint, pid: pid_t, window: AXUIElement,
                                  owner: AXUIElement) -> Bool {
        var hit: AXUIElement?
        guard AXUIElementCopyElementAtPosition(AXUIElementCreateSystemWide(), Float(point.x), Float(point.y), &hit) == .success,
              let node = hit else { return false }
        var hitPID: pid_t = 0
        guard AXUIElementGetPid(node, &hitPID) == .success, hitPID == pid else { return false }
        AXUIElementSetMessagingTimeout(node, 0.10)
        var rawWindow: CFTypeRef?
        guard AXUIElementCopyAttributeValue(node, kAXWindowAttribute as CFString, &rawWindow) == .success,
              let rawWindow, CFGetTypeID(rawWindow) == AXUIElementGetTypeID() else { return false }
        let hitWindow = rawWindow as! AXUIElement
        return OPDSelectionCheck.acceptsDragHit(pid: pid, hitPid: hitPID, window: window, hitWindow: hitWindow,
                                                owner: owner, hit: node, role: { element in
            var role: CFTypeRef?
            guard AXUIElementCopyAttributeValue(element, kAXRoleAttribute as CFString, &role) == .success else { return nil }
            return role as? String
        }, parent: { element in
            var parent: CFTypeRef?
            guard AXUIElementCopyAttributeValue(element, kAXParentAttribute as CFString, &parent) == .success,
                  let parent, CFGetTypeID(parent) == AXUIElementGetTypeID() else { return nil }
            let next = parent as! AXUIElement
            AXUIElementSetMessagingTimeout(next, 0.10)
            return next
        })
    }

    private func requestSyntheticDrag(at target: NSPoint, generation: Int, backend: SelectionHandleBackend,
                                      shift: Bool, needsClick: Bool) {
        guard let anchor = dragAnchorOppositeQuartzPt else {
            pendingMove = nil
            processNextDrag()
            return
        }
        guard let selectionTarget else {
            hide()
            return
        }
        let press = shift ? CoordHelper.cocoaToQuartz(target) : anchor
        handleQueue.async { [weak self] in
            let allowed = Self.ownsPress(at: press, pid: selectionTarget.pid,
                                         window: selectionTarget.window, owner: backend.owner)
            DispatchQueue.main.async { [weak self] in
                guard let self, self.isCurrentDrag(generation) else { return }
                guard allowed, AXIsProcessTrusted() else {
                    self.hide()
                    return
                }
                if needsClick {
                    self.clearSelectionThenDrag(at: target, generation: generation, backend: backend)
                } else {
                    self.beginSyntheticMouseDrag(at: target, shift: shift)
                    self.pendingMove = nil
                    self.processNextDrag()
                }
            }
        }
    }

    private func clearSelectionThenDrag(at target: NSPoint, generation: Int, backend: SelectionHandleBackend) {
        guard let dragPid, let anchor = dragAnchorOppositeQuartzPt,
              let down = mouseEvent(.leftMouseDown, at: anchor), let up = mouseEvent(.leftMouseUp, at: anchor) else {
            pendingMove = nil
            processNextDrag()
            return
        }
        onSyntheticPointerMove?()
        mouseEvent(.mouseMoved, at: anchor)?.postToPid(dragPid)
        down.postToPid(dragPid)
        up.postToPid(dragPid)
        verifyCollapse(at: target, generation: generation, backend: backend, remaining: 5)
    }

    private func verifyCollapse(at target: NSPoint, generation: Int, backend: SelectionHandleBackend, remaining: Int) {
        handleQueue.asyncAfter(deadline: .now() + 0.015) { [weak self] in
            let length: Int?
            switch backend {
            case .webKit(let element, _, _):
                length = AXTextMarkerBridge.webKitSelectionLength(element: element)
            case .cfRange(let element, _, _):
                length = AXTextMarkerBridge.selectedRange(element: element, allowEmpty: true)?.length
            case .pdfContainer(let container, _, _):
                length = AXTextMarkerBridge.pdfSelectionText(container: container)?.utf16.count
            }
            let cleared = OPDSelectionCheck.confirmsEmpty(length)
            DispatchQueue.main.async { [weak self] in
                guard let self, self.isCurrentDrag(generation) else { return }
                if !cleared && remaining > 1 {
                    self.verifyCollapse(at: target, generation: generation, backend: backend, remaining: remaining - 1)
                    return
                }
                guard cleared else {
                    self.hide()
                    return
                }
                self.requestSyntheticDrag(at: target, generation: generation, backend: backend,
                                          shift: false, needsClick: false)
            }
        }
    }

    private func beginSyntheticMouseDrag(at target: NSPoint, shift: Bool) {
        let point = CoordHelper.cocoaToQuartz(target)
        guard let dragPid, let anchor = dragAnchorOppositeQuartzPt,
              let down = mouseEvent(.leftMouseDown, at: shift ? point : anchor, shift: shift),
              let drag = mouseEvent(.leftMouseDragged, at: point, shift: shift) else { return }
        onSyntheticPointerMove?()
        down.postToPid(dragPid)
        if !shift {
            let middle = CGPoint(x: (anchor.x + point.x) / 2, y: (anchor.y + point.y) / 2)
            mouseEvent(.leftMouseDragged, at: middle)?.postToPid(dragPid)
        }
        drag.postToPid(dragPid)
        isSyntheticMouseDragging = true
        isSyntheticShiftDrag = shift
        lastSyntheticDragQuartzPt = point
        showApproximateCaret(at: target, isStart: draggedHandleIsStart)
    }

    private func continueSyntheticMouseDrag(toQuartzPt point: CGPoint) {
        guard let dragPid, let drag = mouseEvent(.leftMouseDragged, at: point, shift: isSyntheticShiftDrag) else { return }
        onSyntheticPointerMove?()
        drag.postToPid(dragPid)
        lastSyntheticDragQuartzPt = point
    }

    private func showApproximateCaret(at targetCaretCocoa: NSPoint, isStart: Bool) {
        let approxH = (isStart ? shownStartCaret?.height : shownEndCaret?.height) ?? 18
        let syntheticRect = NSRect(x: targetCaretCocoa.x, y: targetCaretCocoa.y - approxH / 2, width: 2, height: approxH)
        applyPair(caretRect: syntheticRect, isStart: isStart, syncTouchPanel: false)
    }

    private func finishSyntheticMouseDragIfNeeded(pointerTakeover: Bool) {
        guard isSyntheticMouseDragging, let dragPid else { return }
        onSyntheticPointerMove?()
        let wasShift = isSyntheticShiftDrag
        isSyntheticMouseDragging = false
        isSyntheticShiftDrag = false
        let endPt = pointerTakeover ? CoordHelper.cocoaToQuartz(NSEvent.mouseLocation)
                                    : (lastSyntheticDragQuartzPt ?? dragAnchorOppositeQuartzPt ?? .zero)
        let anchorPt = dragAnchorOppositeQuartzPt ?? endPt
        lastSyntheticDragQuartzPt = nil

        // Make BOTH touch-capture panels pass-through BEFORE posting leftMouseUp!
        // Otherwise if endPt lands inside the dragged handle's own 44x58 floating panel,
        // The overlay steals leftMouseUp and leaves Chromium/NagiCode stuck in mouse-down/drag state (blocking 1-finger scroll)!
        leftTouchPanel.ignoresMouseEvents = true
        rightTouchPanel.ignoresMouseEvents = true

        if let src = CGEventSource(stateID: .privateState),
           let up = CGEvent(mouseEventSource: src, mouseType: .leftMouseUp, mouseCursorPosition: endPt, mouseButton: .left) {
            up.setIntegerValueField(.mouseEventClickState, value: 1)
            up.flags = wasShift ? .maskShift : []
            up.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
            up.postToPid(dragPid)
            if wasShift {
                if let clr = CGEvent(source: src) {
                    clr.type = .flagsChanged
                    clr.flags = []
                    clr.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
                    clr.postToPid(dragPid)
                }
            }
            // A physical pointer now owns the cursor. Do not warp it back to the selection.
            if pointerTakeover { return }
            // Settle cursor cleanly inside the selection midpoint (away from window borders)
            let settlePt = CGPoint(x: (anchorPt.x + endPt.x) / 2.0, y: (anchorPt.y + endPt.y) / 2.0)
            if let mv = CGEvent(mouseEventSource: src, mouseType: .mouseMoved, mouseCursorPosition: settlePt, mouseButton: .left) {
                mv.flags = []
                mv.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
                mv.postToPid(dragPid)
            }
        }
        OPDTouchLog.debug("handles: finished synthetic drag at (\(Int(endPt.x)),\(Int(endPt.y)))")
    }

    private func hidePanelsOnly(pointerTakeover: Bool = false) {
        leftTouchView.cancelDrag()
        rightTouchView.cancelDrag()
        resetDrag(pointerTakeover: pointerTakeover)
        for p in [leftVisualPanel, rightVisualPanel, leftTouchPanel, rightTouchPanel] {
            if p.isVisible {
                p.orderOut(nil)
                p.alphaValue = 1
            }
        }
        leftTouchPanel.ignoresMouseEvents = false
        rightTouchPanel.ignoresMouseEvents = false
    }

    /// Full hide & teardown (called when user clears selection, switches app, or taps an action).
    func hide(pointerTakeover: Bool = false) {
        selectionTarget = nil
        shownStartCaret = nil
        shownEndCaret = nil
        currentBackend = nil
        hidePanelsOnly(pointerTakeover: pointerTakeover)
    }

    func contains(cocoaPoint pt: NSPoint) -> Bool {
        let inL = leftTouchPanel.isVisible && leftTouchPanel.frame.insetBy(dx: -10, dy: -10).contains(pt)
        let inR = rightTouchPanel.isVisible && rightTouchPanel.frame.insetBy(dx: -10, dy: -10).contains(pt)
        return inL || inR
    }
}
