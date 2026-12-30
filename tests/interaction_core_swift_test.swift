// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDInteractionCore.swift:
//   1. Rotation normalization & Quartz <-> AppKit rect conversion
//   2. Adaptable window filtering (resizable, non-minimized, non-fullscreen, standard window)
//   3. Rotation window adaptation geometry (near-full, single-axis full, proportional, same-orientation, min floor)
//   4. Post-resize origin clamping when app enforces a larger minSize
//   5. Double-tap detector (native clickCount == 2, touch-synthesized clickCount == 1, jitter/timeout/triple-tap)
//   6. Focused input hit-testing with tolerance and empty-frame fallback
//   7. Multi-display built-in selection, external orientation alignment, and window scoping
//   8. Portrait secondary window (AXSheet / AXDialog / oversized panel) fit, pan HUD, and cooldown

import ApplicationServices
import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func checkRect(_ a: CGRect?, _ b: CGRect, tol: CGFloat = 1.5, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    guard let a else {
        fputs("FAIL [\(file):\(line)]: \(msg) — got nil, expected \(b)\n", stderr)
        failures += 1
        return
    }
    let ok = abs(a.minX - b.minX) <= tol
        && abs(a.minY - b.minY) <= tol
        && abs(a.width - b.width) <= tol
        && abs(a.height - b.height) <= tol
    if !ok {
        fputs("FAIL [\(file):\(line)]: \(msg) — got \(a), expected \(b)\n", stderr)
        failures += 1
    }
}

@main
struct InteractionCoreSwiftTest {
    static func main() {
        testWindowPull()
        testFullScreenFallback()
        testRotationAndCoords()
        testAdaptableWindowFilter()
        testWindowAdaptGeometry()
        testClampOriginAfterResize()
        testDoubleTapDetector()
        testPointMatchesFocusedInput()
        testMultiDisplayOrientationAndWindowScoping()
        testPortraitSecondaryWindowFit()
        testSelectionPolicy()

        if failures > 0 {
            fputs("FAILED: interaction_core_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: interaction_core_swift_test")
    }

    private static func testSelectionPolicy() {
        var comparison = OPDDeferredComparison()
        comparison.request()
        check(!comparison.takeIfIdle(inspecting: true, scheduled: false, comparing: false),
              "550 ms deadline arrives during the second inspection")
        check(comparison.takeIfIdle(inspecting: false, scheduled: false, comparing: false),
              "600 ms empty result releases the delayed comparison")
        check(!comparison.takeIfIdle(inspecting: false, scheduled: false, comparing: false),
              "completion callbacks cannot replay a consumed comparison")
        comparison.request()
        check(!comparison.takeIfIdle(inspecting: false, scheduled: true, comparing: false), "wait for a retry")
        check(!comparison.takeIfIdle(inspecting: false, scheduled: false, comparing: true), "wait for the baseline")
        comparison.cancel()
        check(!comparison.takeIfIdle(inspecting: false, scheduled: false, comparing: false),
              "switching focus or stopping cancels a due comparison")
        var observed = OPDSelectionCheck.observedWindow(12) { _ in false }
        check(observed == nil, "a failed destruction observer must not be cached")
        if observed != 12 { observed = OPDSelectionCheck.observedWindow(12) { _ in true } }
        check(observed == 12, "retry registration for the same window")
        check(OPDSelectionCheck.emptyResult(canShowPaste: false, retryDelay: 0.18) == .retry(0.18),
              "first empty read schedules a retry")
        check(OPDSelectionCheck.emptyResult(canShowPaste: false, retryDelay: nil) == .hideOnly,
              "second empty read leaves the delayed comparison scheduled")
        check(OPDSelectionCheck.emptyResult(canShowPaste: true, retryDelay: 0.18) == .paste,
              "empty-field paste takes priority over a retry")
        let visible = CGRect(x: 0, y: 74, width: 1008, height: 566)
        let keyboard = CGRect(x: 0, y: 88, width: 346, height: 362)
        let bar = CGRect(x: 277, y: 372, width: 304, height: 40)
        let shifted = OPDSelectionCheck.toolbarFrame(bar, avoiding: keyboard, visible: visible)
        check(visible.contains(shifted) && shifted.minX > keyboard.maxX && shifted.minY == bar.minY,
              "keep the Terminal copy button beside the floating keyboard")
        check(OPDSelectionCheck.toolbarFrame(bar, avoiding: nil, visible: visible) == bar, "keyboard hidden")
        let docked = CGRect(x: 0, y: 0, width: 1008, height: 380)
        let raised = OPDSelectionCheck.toolbarFrame(bar, avoiding: docked, visible: visible)
        check(visible.contains(raised) && raised.minY > docked.maxY, "move above a docked keyboard")
        let cn = Locale(identifier: "zh_CN")
        let cnURL = OPDSelectionCheck.searchURL(text: " C++ & 中文# ", locale: cn)
        check(cnURL?.host == "www.baidu.com" && cnURL?.path == "/s", "mainland search provider")
        let hans = OPDSelectionCheck.searchURL(text: "资料", locale: Locale(identifier: "zh-Hans"))
        check(hans?.host == "www.baidu.com", "simplified Chinese without an explicit region")
        let singapore = OPDSelectionCheck.searchURL(text: "资料", locale: Locale(identifier: "zh-Hans-SG"))
        check(singapore?.host == "www.bing.com", "explicit region takes precedence over script")
        let items = cnURL.flatMap { URLComponents(url: $0, resolvingAgainstBaseURL: false)?.queryItems }
        check(items == [URLQueryItem(name: "wd", value: "C++ & 中文#")] && cnURL?.absoluteString.contains("%2B") == true,
              "search data stays in a single form-safe query item")
        check(OPDSelectionCheck.searchURL(text: "  ", locale: cn) == nil, "empty selection stays local")
        let other = OPDSelectionCheck.searchURL(text: "help", locale: Locale(identifier: "en_GB"))
        check(other?.host == "www.bing.com" && other?.query == "q=help", "other regions")
        let ranges = ["", "field text"]
        let preferred = OPDSelectionCheck.preferredSelection(in: ranges[...], read: { $0 }, hasText: { !$0.isEmpty })
        check(preferred == "field text", "poll and inspection prefer focused text over a range-only web area")
        func afterPresentation(_ selection: String?, previous: String?, changed: Bool = false) -> OPDSelectionCheck.PollAction {
            OPDSelectionCheck.pollAction(selection: selection, previous: previous, presented: "B",
                                         focusChanged: changed, previousCopy: nil, copy: nil)
        }
        check(afterPresentation("B", previous: "A", changed: true) == .keep, "new field already presented before poll")
        check(afterPresentation("B", previous: "A") == .keep, "copy dismissed the selection before poll")
        check(afterPresentation(nil, previous: nil) == .dismiss, "selection presented then cleared between two empty polls")
        check(afterPresentation("C", previous: "A") == .inspect, "new selection after presentation")
        check(afterPresentation("A", previous: "A") == .inspect, "selection reverted after presentation")
        // 550 ms comparison drained after a 600 ms inspection showed B through a hit element.
        func hiddenBaseline(copy previousCopy: Bool?, inspected: Bool?) -> (presented: String?, previous: String?, copy: Bool?) {
            OPDSelectionCheck.pollBaseline(presenting: "B", observable: false, previous: "A",
                                           previousCopy: previousCopy, inspectedCopy: inspected)
        }
        func afterHidden(_ base: (presented: String?, previous: String?, copy: Bool?), _ selection: String?,
                         copy: Bool?, changed: Bool = false) -> OPDSelectionCheck.PollAction {
            OPDSelectionCheck.pollAction(selection: selection, previous: base.previous, presented: base.presented,
                                         focusChanged: changed, previousCopy: base.copy, copy: copy)
        }
        let hidden = hiddenBaseline(copy: true, inspected: nil)
        check(afterHidden(hidden, nil, copy: true) == .keep,
              "a fast poll that cannot see a hit-element selection must not dismiss it")
        check(afterHidden(hidden, nil, copy: false) == .dismiss,
              "the host clearing a hit-element selection still flips Copy off")
        check(afterHidden(hiddenBaseline(copy: false, inspected: nil), nil, copy: true) == .inspectMenu,
              "a selection published only through Copy turning on is still inspected")
        check(afterHidden(hidden, nil, copy: true, changed: true) == .dismiss,
              "moving focus away from a hit-element selection dismisses it")
        check(afterHidden(hidden, "B", copy: true) == .inspect,
              "a late focused publication of the same selection is still inspected")
        let inspected = hiddenBaseline(copy: false, inspected: true)
        check(inspected.copy == true, "the inspection's Copy state replaces an older poll's")
        check(afterHidden(inspected, nil, copy: false) == .dismiss,
              "Copy turning off after an inspection saw it on dismisses the selection")
        let seen = OPDSelectionCheck.pollBaseline(presenting: "B", observable: true, previous: "A",
                                                  previousCopy: false, inspectedCopy: true)
        check(seen.presented == "B" && seen.previous == "A" && seen.copy == false,
              "focused selections keep the poll baseline")
        let unnamed = OPDSelectionCheck.pollBaseline(presenting: nil as String?, observable: true, previous: "A",
                                                     previousCopy: nil, inspectedCopy: true)
        check(unnamed.presented == nil && unnamed.previous == nil && unnamed.copy == true,
              "an unnamed selection cannot be compared to an old poll selection")
        let paste = OPDSelectionCheck.pollAction(selection: nil as String?, previous: nil, presented: nil,
                                                 focusChanged: false, previousCopy: nil, copy: false)
        check(paste == .keep, "an empty paste toolbar starts with no earlier selection to dismiss")
        check(OPDSelectionCheck.validWindow(12, fieldOwner: 13) == nil, "reject conflicting AX field owner")
        check(OPDSelectionCheck.validWindow(12, fieldOwner: nil) == 12, "menu-only window")
        check(OPDSelectionCheck.windowRead(available: false, retryDelay: 0.18) == .retry(0.18), "retry after lift")
        check(OPDSelectionCheck.windowRead(available: false, retryDelay: nil) == .dismiss, "only one retry")
        check(OPDSelectionCheck.windowRead(available: true, retryDelay: nil) == .ready, "window recovered")
        check(!OPDSelectionCheck.confirmsEmpty(nil), "AX timeout cannot confirm a collapsed selection")
        check(!OPDSelectionCheck.confirmsEmpty(1), "whitespace can still be dragged")
        check(OPDSelectionCheck.confirmsEmpty(0), "explicitly empty selection")
        check(OPDSelectionCheck.allowsPasteOnLift(rapidTap: true, scrolled: false, distance: 1),
              "a direct double tap can request paste without a mouse-up event")
        check(!OPDSelectionCheck.allowsPasteOnLift(rapidTap: true, scrolled: true, distance: 1),
              "scroll cannot request paste")
        check(!OPDSelectionCheck.allowsPasteOnLift(rapidTap: true, scrolled: false, distance: 25),
              "drag cannot request paste")
        func hit(_ pid: pid_t, _ window: Int?, _ roles: [String]) -> Bool {
            OPDSelectionCheck.acceptsDragHit(pid: 5, hitPid: pid, window: 27, hitWindow: window,
                                             owner: roles.count, hit: 0, role: { roles[$0] }, parent: { $0 + 1 })
        }
        check(hit(5, 27, []), "selection owns the press")
        check(!hit(6, 27, []) && !hit(5, 28, []), "foreign process or covering window")
        check(!hit(5, nil, []) && !hit(5, 27, ["AXButton"]), "unknown window or a different control")
        let pdf = ["AXStaticText", "AXPage"]
        check(OPDSelectionCheck.canStartDrag(anchor: .zero) { _ in hit(5, 27, pdf) },
              "PDF text belongs to its document through a page")
        check(!OPDSelectionCheck.canStartDrag(anchor: .zero) { _ in hit(5, 28, pdf) },
              "do not collapse a PDF selection behind another window")
        check(!hit(5, 27, ["AXStaticText", "AXLink", "AXPage"]), "never click through a PDF link")
        check(!OPDSelectionCheck.canStartDrag(anchor: nil) { _ in fatalError("no opposite endpoint") },
              "ignore one unavailable CFRange move when only one endpoint is visible")
        let drag = BlockOperation {}
        check(OPDSelectionCheck.mayWrite(drag, secure: false), "active drag")
        check(!OPDSelectionCheck.mayWrite(drag, secure: true), "secure input blocks the write")
        drag.cancel()
        check(!OPDSelectionCheck.mayWrite(drag, secure: false), "cancelled during marker lookup")
        check(!OPDSelectionCheck.acceptsAction(original: "field A", current: "field B", protected: false),
              "focus changed in the same app")
        check(!OPDSelectionCheck.acceptsAction(original: "A", current: "A", protected: true), "protected input")
        let menuFocus: [Int?] = [12, nil]
        check(OPDSelectionCheck.acceptsAction(original: menuFocus, current: [12, nil], protected: false),
              "a menu-only app can copy from the same window without a focused field")
        check(!OPDSelectionCheck.acceptsAction(original: menuFocus, current: [13, nil], protected: false),
              "a menu-only action cannot follow focus to another window")
        var baseline = OPDSelectionBaseline()
        baseline.start(skipExisting: true)
        func poll(current: Bool = true, window: Bool = true, scheduled: Bool = false) -> OPDSelectionBaseline.Decision {
            baseline.acceptPoll(isCurrent: current, windowAvailable: window, checkScheduled: scheduled)
        }
        check(poll(current: false) == .ignore && baseline.pending, "mouse down invalidated first read")
        check(poll(window: false) == .dismiss && baseline.pending, "missing window hides stale UI without consuming the baseline")
        check(poll(scheduled: true) == .record, "record a valid initial baseline even with a pending lift check")
        check(poll(window: false, scheduled: true) == .ignore, "invalid poll must not cancel a pending lift retry")
        check(poll(scheduled: true) == .ignore, "the lift retry has priority once the window recovers")
        check(poll() == .compare, "subsequent changes can show the toolbar")
        check(poll(window: false) == .dismiss, "closing the last window hides the selection")
        baseline.start(skipExisting: false)
        check(poll() == .compare, "always-on mode needs no baseline")
        // A Safari selection 100 ms into a 500 ms scroll pause gets no second notification.
        check(abs(OPDSelectionCheck.delay(0.34, now: 10.1, suppressedUntil: 10.5) - 0.4) < 0.001,
              "retain a selection notification until scroll settles")
        check(OPDSelectionCheck.delay(0.14, now: 10.6, suppressedUntil: 10.5) == 0.14,
              "normal touch delay after scroll")
        check(OPDSelectionCheck.needsReadOnLift(distance: 0, duration: 0.52, rapidTap: false, scrolled: false),
              "stationary long press checks the selection")
        check(OPDSelectionCheck.needsReadOnLift(distance: 1, duration: 0.1, rapidTap: true, scrolled: false),
              "double tap checks the selection")
        check(!OPDSelectionCheck.needsReadOnLift(distance: 1, duration: 0.1, rapidTap: false, scrolled: false),
              "plain tap avoids showing a stale selection")
        check(!OPDSelectionCheck.needsReadOnLift(distance: 65, duration: 0.6, rapidTap: true, scrolled: true),
              "scroll never counts as a selection gesture")
        for source in [OPDPointerSource.unknown, .touch, .pointer] {
            check(!OPDSelectionMode.off.enablesSelection(source: source, directTouch: true), "disabled selection")
            check(OPDSelectionMode.always.enablesSelection(source: source, directTouch: false), "forced selection")
            check(!OPDSelectionMode.automatic.enablesSelection(source: source, directTouch: false), "pointer mode")
            check(OPDSelectionMode.automatic.enablesSelection(source: source, directTouch: true) == (source == .touch),
                  "only verified direct contact enables auto selection")
        }
        for product in [0x9967, 0x9968] {
            check(OPDSelectionMode.isScreenDriver(vendor: 0x27c6, product: product, name: ""), "GT9966 pointer")
            check(!OPDSelectionMode.isScreenDriver(vendor: 0x046d, product: product, name: "Mouse"), "external mouse")
        }
    }

    private static func testRotationAndCoords() {
        let primary = CGRect(x: 0, y: 0, width: 800, height: 600)
        let left = primary.offsetBy(dx: -800, dy: 0)
        let point = CGPoint(x: -10, y: 40)
        check(opdScreen(at: point, screens: [], main: primary, frame: { $0 }) == nil, "display list unavailable")
        check(opdScreen(at: point, screens: [primary, left], main: primary, frame: { $0 }) == left, "screen under finger")
        check(opdScreen(at: point, screens: [primary], main: nil, frame: { $0 }) == primary, "main unavailable")
        check(opdNormalizeRotationDeg(0) == 0, "norm 0")
        check(opdNormalizeRotationDeg(90) == 90, "norm 90")
        check(opdNormalizeRotationDeg(180) == 180, "norm 180")
        check(opdNormalizeRotationDeg(270) == 270, "norm 270")
        check(opdNormalizeRotationDeg(-90) == 270, "norm -90")
        check(opdNormalizeRotationDeg(450) == 90, "norm 450")

        check(!opdIsLandscapeRotation(0), "0 is portrait")
        check(opdIsLandscapeRotation(90), "90 is landscape")
        check(!opdIsLandscapeRotation(180), "180 is portrait")
        check(opdIsLandscapeRotation(270), "270 is landscape")

        let q = CGRect(x: 100, y: 24, width: 1000, height: 700)
        let ak = opdQuartzToAppKitRect(q, primaryScreenMaxY: 840)
        checkRect(ak, CGRect(x: 100, y: 116, width: 1000, height: 700), "quartz -> appkit")
        let back = opdAppKitToQuartzRect(ak, primaryScreenMaxY: 840)
        checkRect(back, q, "appkit -> quartz roundtrip")

        let landVF = CGRect(x: 0, y: 60, width: 1260, height: 756)
        let portVF = CGRect(x: 0, y: 60, width: 840, height: 1176)
        check(opdShouldTriggerRotationAdapt(oldDeg: 270, newDeg: 0, oldVisible: landVF, newVisible: portVF), "270->0 triggers")
        check(!opdShouldTriggerRotationAdapt(oldDeg: 270, newDeg: 270, oldVisible: landVF, newVisible: CGRect(x: 0, y: 50, width: 1008, height: 600)), "same deg scale change ignored")
    }

    private static func testAdaptableWindowFilter() {
        check(opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "standard resizable")
        check(opdIsAdaptableWindow(role: "AXWindow", subrole: "", isMinimized: false, isFullScreen: false, isSizeSettable: true), "empty subrole resizable")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: false), "fixed size rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: true, isFullScreen: false, isSizeSettable: true), "minimized rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: true, isSizeSettable: true), "fullscreen rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXDialog", isMinimized: false, isFullScreen: false, isSizeSettable: true), "dialog rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXFloatingWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "floating rejected")
        check(!opdIsAdaptableWindow(role: "AXSheet", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "sheet rejected")
    }

    private static func testWindowAdaptGeometry() {
        let landVF = CGRect(x: 0, y: 60, width: 1260, height: 756)
        let portVF = CGRect(x: 0, y: 60, width: 840, height: 1176)

        // 1. Near-full window fills new visible frame in both directions
        let nearFullLand = CGRect(x: 8, y: 66, width: 1244, height: 740)
        checkRect(opdComputeAdaptedWindowFrame(current: nearFullLand, oldVisible: landVF, newVisible: portVF), portVF, "near-full land -> port")
        checkRect(opdComputeAdaptedWindowFrame(current: portVF, oldVisible: portVF, newVisible: landVF), landVF, "full port -> land")

        // 2. Same-orientation (90 <-> 270): in-bounds stays nil, out-of-bounds clamps
        let mid = CGRect(x: 200, y: 120, width: 600, height: 500)
        check(opdComputeAdaptedWindowFrame(current: mid, oldVisible: landVF, newVisible: landVF) == nil, "same orient in-bounds unchanged")
        let oob = CGRect(x: 900, y: 120, width: 600, height: 500)
        checkRect(opdComputeAdaptedWindowFrame(current: oob, oldVisible: landVF, newVisible: landVF), CGRect(x: 660, y: 120, width: 600, height: 500), "same orient oob clamped")

        // 3. Single-axis near-full width: stays full width, height scales proportionally
        let wideOnly = CGRect(x: 0, y: 400, width: 1260, height: 378) // ratioH = 0.5
        if let adapted = opdComputeAdaptedWindowFrame(current: wideOnly, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.width - 840) <= 1, "wideOnly stays full width: \(adapted)")
            check(abs(adapted.height - 588) <= 2, "wideOnly scales height to 50%: \(adapted)")
            check(adapted.minX >= portVF.minX && adapted.maxX <= portVF.maxX && adapted.minY >= portVF.minY && adapted.maxY <= portVF.maxY, "wideOnly inside portVF")
        } else {
            check(false, "wideOnly should adapt")
        }

        // 4. Centered non-full window preserves centered alignment and scales cleanly
        let centered = CGRect(x: 315, y: 249, width: 630, height: 378) // 50% x 50%, centered
        if let adapted = opdComputeAdaptedWindowFrame(current: centered, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.width - 420) <= 2 && abs(adapted.height - 588) <= 2, "centered 50% scaled: \(adapted)")
            check(abs(adapted.midX - portVF.midX) <= 2 && abs(adapted.midY - portVF.midY) <= 2, "centered stays centered: \(adapted)")
        } else {
            check(false, "centered should adapt")
        }

        // 5. Left-docked window stays left-docked
        let leftWin = CGRect(x: 0, y: 60, width: 630, height: 756) // 50% x 100%, left
        if let adapted = opdComputeAdaptedWindowFrame(current: leftWin, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.minX - 0) <= 1, "leftWin stays left: \(adapted)")
            check(abs(adapted.height - 1176) <= 1, "leftWin stays full height: \(adapted)")
        } else {
            check(false, "leftWin should adapt")
        }

        // 6. Small window avoids getting crushed below min floor (360x320)
        let smallPort = CGRect(x: 170, y: 400, width: 500, height: 400) // ratioH = 400/1176 = 0.34 -> 257 < 320
        if let adapted = opdComputeAdaptedWindowFrame(current: smallPort, oldVisible: portVF, newVisible: landVF) {
            check(adapted.height >= 320, "small window height floor respected: \(adapted)")
        } else {
            check(false, "smallPort should adapt")
        }
    }

    private static func testClampOriginAfterResize() {
        let vf = CGRect(x: 0, y: 60, width: 672, height: 924)
        // Fits cleanly -> nil
        check(opdClampOriginAfterResize(actual: CGRect(x: 10, y: 100, width: 600, height: 500), targetVisible: vf) == nil, "fits cleanly -> nil")
        // Overflows right edge due to minSize
        if let pt = opdClampOriginAfterResize(actual: CGRect(x: 200, y: 100, width: 600, height: 500), targetVisible: vf) {
            check(abs(pt.x - 72) <= 1 && abs(pt.y - 100) <= 1, "right overflow pushed left: \(pt)")
        } else {
            check(false, "right overflow should clamp")
        }
        // Wider than visible frame -> pin left edge at minX
        if let pt = opdClampOriginAfterResize(actual: CGRect(x: 50, y: 100, width: 720, height: 500), targetVisible: vf) {
            check(abs(pt.x - 0) <= 1, "wider than screen pinned left: \(pt)")
        } else {
            check(false, "wider than screen should clamp")
        }
    }

    private static func testFullScreenFallback() {
        check(opdWindowElement(nil) == nil, "absent window")
        check(opdWindowElement("AXWindow" as CFString) == nil, "wrong AX result type")
        let app = AXUIElementCreateApplication(getpid())
        check(opdWindowElement(app) === app, "valid AX reference")
        for desired in [false, true] {
            check(opdCanToggleFullScreen(desired: desired, read: .success, current: !desired), "opposite state")
            check(!opdCanToggleFullScreen(desired: desired, read: .success, current: desired), "already there")
            check(!opdCanToggleFullScreen(desired: desired, read: .success, current: nil), "invalid value")
            check(!opdCanToggleFullScreen(desired: desired, read: .cannotComplete, current: nil), "read timeout")
            check(opdCanToggleFullScreen(desired: desired, read: .attributeUnsupported, current: nil) == desired,
                  "unsupported attribute permits explicit entry only")
        }

        // Z-order A1, B1, A2. A1 is the primary and A3 is on another Space.
        let owners: [CGWindowID: pid_t] = [1: 10, 2: 10, 3: 10, 4: 20, 5: 30]
        var queries: [pid_t] = []
        func load(_ pid: pid_t) -> [CGWindowID: String] {
            queries.append(pid)
            return pid == 10 ? [2: "A2", 3: "A3"] : [4: "B1"]
        }
        let companions = opdCompanionWindows(visible: [1, 4, 4, 2], owners: owners, maxCount: 3,
                                             load: load, eligible: { _ in true })
        check(companions == ["B1", "A2"], "visible windows in front-to-back order without duplicates")
        check(queries == [10, 20], "query each application once")
        queries.removeAll()
        _ = opdCompanionWindows(visible: [1, 4, 5], owners: owners, maxCount: 1, load: load, eligible: { _ in true })
        check(queries == [10, 20], "stop before querying the unused third application")
        for fixed in [kAXSizeAttribute, kAXPositionAttribute] {
            let flexible = opdCompanionWindows(visible: [4, 2], owners: owners, maxCount: 1, load: load) { window in
                opdCanArrangeWindow { attribute, writable in
                    writable = DarwinBoolean(window != "B1" || (attribute as String) != fixed)
                    return .success
                }
            }
            check(flexible == ["A2"], "a fixed window does not consume the available slot")
        }
        check(!opdCanArrangeWindow { _, writable in
            writable = true
            return .cannotComplete
        }, "a failed AX query cannot confirm writability")
        var moves = 0
        var changes: [Bool] = []
        let refused = opdWriteWindowFrame(enhancedUI: true, setEnhancedUI: { value in
            changes.append(value)
            return value ? .success : .cannotComplete
        }, resize: { .cannotComplete }, move: { moves += 1; return .success })
        check(changes == [false, true], "restore an originally enabled AX setting after a timeout")
        check(refused == .cannotComplete && moves == 0, "stop at the first rejected resize")
        var resizes = 0
        let blocked = opdWriteWindowFrame(enhancedUI: false, setEnhancedUI: { _ in
            check(false, "leave an originally disabled AX setting alone")
            return .failure
        }, resize: { resizes += 1; return .success }, move: { .failure })
        check(blocked == .failure && resizes == 1, "no retry after a rejected move")

        func actions(_ write: AXError, _ button: AXError = .noValue,
                     focused: Bool = true, losesFocus: Bool = false) -> [String] {
            var targetIsCurrent = focused
            var calls: [String] = []
            opdFullScreenFallback(after: write, canToggle: { targetIsCurrent }, pressButton: {
                calls.append("button")
                if losesFocus { targetIsCurrent = false }
                return button
            }, sendShortcut: {
                calls.append("shortcut")
            })
            return calls
        }
        // A slow AppKit host still reports full screen after accepting the exit.
        check(actions(.success).isEmpty, "no toggle while the Space transition is pending")
        check(actions(.cannotComplete).isEmpty, "write timeout may mean delivery")
        check(actions(.invalidUIElement).isEmpty, "stale window")
        check(actions(.attributeUnsupported, .success) == ["button"], "button accepted")
        check(actions(.attributeUnsupported, .cannotComplete) == ["button"], "button timeout")
        check(actions(.attributeUnsupported) == ["button", "shortcut"], "missing button")
        check(actions(.notImplemented, .actionUnsupported) == ["button", "shortcut"], "no press action")
        check(actions(.attributeUnsupported, focused: false).isEmpty, "window already changed")
        check(actions(.attributeUnsupported, losesFocus: true) == ["button"], "focus lost before shortcut")
    }

    private static func testWindowPull() {
        let checks = OPDWindowPull.transitionChecks
        check(checks.count <= 3 && checks.allSatisfy { $0 > 0 && $0 <= 1 }, "bounded Space transition checks")
        func points(_ down: CGFloat, dx: CGFloat = 0, count: Int = 3) -> [OPDTouchPoint] {
            var result: [OPDTouchPoint] = []
            for n in 0..<count {
                let position = CGPoint(x: 220 + CGFloat(n) * 65 + dx, y: 600 - down)
                result.append(OPDTouchPoint(id: UInt8(n), position: position))
            }
            return result
        }
        var pull = OPDWindowPull()
        _ = pull.update(points(0), now: 0)
        check(pull.update(points(24), now: 0.1) == .progress(24, readyToExit: false), "short pull")
        check(pull.update(points(24, count: 2), now: 0.2) == .showPanel, "staggered lift commits once")
        check(pull.update([], now: 0.3) == nil, "last lift does not fire twice")
        _ = pull.update(points(0), now: 1)
        check(pull.update(points(82), now: 1.1) == .progress(82, readyToExit: true), "exit threshold")
        check(pull.update([], now: 1.2) == .exitFullScreen, "deep pull")
        _ = pull.update(points(0), now: 2)
        _ = pull.update(points(36), now: 2.1)
        _ = pull.update(points(6), now: 2.2)
        check(pull.update([], now: 2.3) == .cancel, "retracted pull")
        _ = pull.update(points(0), now: 3)
        _ = pull.update(points(95), now: 3.1)
        check(pull.update(points(95, count: 4), now: 3.2) == .cancel, "fourth finger cancels")
        pull.dismissPanel()
        check(pull.update(points(95), now: 3.3) == nil, "lifting only the fourth finger cannot rearm")
        check(pull.update(points(190), now: 3.4) == nil, "three remaining fingers stay locked out")
        check(pull.update([], now: 3.5) == nil, "no exit after fourth finger")
        _ = pull.update(points(0), now: 4)
        _ = pull.update(points(3, dx: 60), now: 4.1)
        check(pull.update(points(100), now: 4.2) == nil, "horizontal edit swipe stays locked out")
        _ = pull.update([], now: 4.3)
        _ = pull.update(points(0), now: 5)
        _ = pull.update(points(90), now: 5.1)
        pull.reset()
        check(pull.update([], now: 5.2) == nil, "system cancellation is not a lift")
    }

    private static func testDoubleTapDetector() {
        var det = OPDDoubleTapDetector()
        // Native clickCount == 2
        check(!det.recordMouseDown(timestamp: 1.00, location: CGPoint(x: 100, y: 200), clickCount: 1), "native 1st click")
        check(det.recordMouseDown(timestamp: 1.15, location: CGPoint(x: 102, y: 198), clickCount: 2), "native 2nd click")
        // Triple click does not re-trigger
        check(!det.recordMouseDown(timestamp: 1.28, location: CGPoint(x: 102, y: 198), clickCount: 3), "triple click ignored")

        // Touch-synthesized clickCount == 1 pair within interval & jitter tolerance
        check(!det.recordMouseDown(timestamp: 2.00, location: CGPoint(x: 300, y: 400), clickCount: 1), "touch 1st tap")
        check(det.recordMouseDown(timestamp: 2.22, location: CGPoint(x: 314, y: 412), clickCount: 1), "touch 2nd tap (18.4pt jitter)")
        // Immediate 3rd tap starts a fresh sequence (not another double tap)
        check(!det.recordMouseDown(timestamp: 2.38, location: CGPoint(x: 314, y: 412), clickCount: 1), "touch 3rd tap resets")

        // Too far apart in distance
        det.reset()
        check(!det.recordMouseDown(timestamp: 3.00, location: CGPoint(x: 100, y: 100), clickCount: 1), "far 1st")
        check(!det.recordMouseDown(timestamp: 3.15, location: CGPoint(x: 160, y: 100), clickCount: 1), "far 2nd rejected")

        // Too slow
        det.reset()
        check(!det.recordMouseDown(timestamp: 4.00, location: CGPoint(x: 100, y: 100), clickCount: 1, maxInterval: 0.40), "slow 1st")
        check(!det.recordMouseDown(timestamp: 4.55, location: CGPoint(x: 101, y: 100), clickCount: 1, maxInterval: 0.40), "slow 2nd rejected")

        // Reset cancels pending tap
        det.reset()
        check(!det.recordMouseDown(timestamp: 5.00, location: CGPoint(x: 100, y: 100), clickCount: 1), "reset 1st")
        det.reset()
        check(!det.recordMouseDown(timestamp: 5.10, location: CGPoint(x: 100, y: 100), clickCount: 1), "after reset 2nd")
    }

    private static func testPointMatchesFocusedInput() {
        let box = CGRect(x: 200, y: 600, width: 400, height: 36)
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 350, y: 618), focusedFrame: box), "inside box")
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 190, y: 644), focusedFrame: box, tolerance: 16), "within tolerance")
        check(!opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 50, y: 100), focusedFrame: box, tolerance: 16), "outside box")
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 50, y: 100), focusedFrame: .zero), "empty frame allowed")
    }

    private static func testMultiDisplayOrientationAndWindowScoping() {
        let extMain = OPDDisplayDescriptor(
            id: 2,
            isBuiltin: false,
            isMain: true,
            isInMirrorSet: false,
            rotationDeg: 0,
            nativeWidth: 1920,
            nativeHeight: 1080,
            frame: CGRect(x: 0, y: 0, width: 1920, height: 1080),
            visibleFrame: CGRect(x: 0, y: 0, width: 1920, height: 1055)
        )
        let builtinSecondary = OPDDisplayDescriptor(
            id: 1,
            isBuiltin: true,
            isMain: false,
            isInMirrorSet: false,
            rotationDeg: 270,
            nativeWidth: 1680,
            nativeHeight: 2520,
            frame: CGRect(x: 1920, y: 0, width: 1260, height: 840),
            visibleFrame: CGRect(x: 1920, y: 60, width: 1260, height: 756)
        )

        // 1. Always picks built-in display even when external DP is Main Display
        let picked = opdSelectBuiltinDisplay([extMain, builtinSecondary])
        check(picked?.id == 1, "selectBuiltinDisplay picks builtin id=1 over external main id=2")

        // 2. Window adaptation scoping: windows on external monitor MUST NOT be resized when tablet rotates
        let winOnExt = CGRect(x: 100, y: 100, width: 1400, height: 900)
        let winOnBuiltin = CGRect(x: 2000, y: 100, width: 900, height: 600)
        check(!opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: winOnExt, builtinScreenFrame: builtinSecondary.frame),
              "window on external monitor must not be adapted on tablet rotation")
        check(opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: winOnBuiltin, builtinScreenFrame: builtinSecondary.frame),
              "window on built-in display should adapt on tablet rotation")

        // 3. All 4 angles (0/90/180/270): standing 1920x1080 external monitor stays upright (0 deg)
        for deg in [0, 90, 180, 270] {
            let extExt = OPDDisplayDescriptor(
                id: 2, isBuiltin: false, isMain: false, isInMirrorSet: false,
                rotationDeg: 0, nativeWidth: 1920, nativeHeight: 1080,
                frame: extMain.frame, visibleFrame: extMain.visibleFrame
            )
            check(opdExternalAlignedRotation(tabletRotationDeg: deg, ext: extExt, extPrevDeg: 0) == nil,
                  "extended upright external stays untouched at tablet \(deg) deg")

            // Mirror propagation (0 -> deg) must restore external to 0 deg for 90/180/270
            let extMirroredDrifted = OPDDisplayDescriptor(
                id: 2, isBuiltin: false, isMain: false, isInMirrorSet: true,
                rotationDeg: deg, nativeWidth: 1920, nativeHeight: 1080,
                frame: extMain.frame, visibleFrame: extMain.visibleFrame
            )
            let restore = opdExternalAlignedRotation(tabletRotationDeg: deg, ext: extMirroredDrifted, extPrevDeg: 0)
            if deg == 0 {
                check(restore == nil, "mirror 0 deg needs no restore")
            } else {
                check(restore == 0, "mirror propagation at \(deg) deg restores external to 0 deg")
            }
        }
    }

    private static func testPortraitSecondaryWindowFit() {
        // 1. Secondary window classification
        check(opdClassifySecondaryWindow(role: "AXSheet", subrole: "", isMinimized: false, isFullScreen: false) == .sheet, "AXSheet role")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXSheet", isMinimized: false, isFullScreen: false) == .sheet, "AXSheet subrole")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXDialog", isMinimized: false, isFullScreen: false) == .dialog, "AXDialog")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXSystemDialog", isMinimized: false, isFullScreen: false) == .dialog, "AXSystemDialog")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false) == nil, "standard ignored")
        check(opdClassifySecondaryWindow(role: "AXSheet", subrole: "", isMinimized: true, isFullScreen: false) == nil, "minimized ignored")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXDialog", isMinimized: false, isFullScreen: true) == nil, "fullscreen ignored")

        // 2. Portrait / narrow monitoring gate
        let portVF = CGRect(x: 0, y: 80, width: 840, height: 1117) // Real OPD2515 2.0x HiDPI portrait visibleFrame
        let landVF = CGRect(x: 0, y: 80, width: 1260, height: 700)
        check(opdShouldMonitorSecondaryOverflow(rotationDeg: 0, visibleFrame: portVF), "0 deg portrait monitored")
        check(opdShouldMonitorSecondaryOverflow(rotationDeg: 180, visibleFrame: portVF), "180 deg portrait monitored")
        check(!opdShouldMonitorSecondaryOverflow(rotationDeg: 90, visibleFrame: landVF), "90 deg landscape idle")
        check(!opdShouldMonitorSecondaryOverflow(rotationDeg: 270, visibleFrame: landVF), "270 deg landscape idle")

        // 3. In-bounds sheet in portrait or landscape -> nil (no-op)
        let inBoundsSheet = CGRect(x: 120, y: 400, width: 600, height: 480)
        let centeredParent = CGRect(x: 43, y: 350, width: 754, height: 685)
        check(opdComputeSecondaryWindowFit(
            secondary: inBoundsSheet,
            kind: .sheet,
            secondarySizeSettable: false,
            secondaryPosSettable: false,
            parent: centeredParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) == nil, "in-bounds sheet unchanged")

        // 4. Non-draggable System Settings AXSheet overflowing right edge -> shift parent left
        let rightParent = CGRect(x: 160, y: 512, width: 754, height: 685)
        let rightOverflowSheet = CGRect(x: 197, y: 650, width: 680, height: 520) // maxX = 877 > 840
        if let adj = opdComputeSecondaryWindowFit(
            secondary: rightOverflowSheet,
            kind: .sheet,
            secondarySizeSettable: false,
            secondaryPosSettable: false,
            parent: rightParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) {
            check(adj.targetSecondaryFrame == nil, "fixed sheet not resized directly")
            if let tp = adj.targetParentFrame {
                let shiftedSheetMaxX = rightOverflowSheet.maxX + (tp.minX - rightParent.minX)
                let shiftedSheetMinX = rightOverflowSheet.minX + (tp.minX - rightParent.minX)
                check(shiftedSheetMaxX <= portVF.maxX && shiftedSheetMinX >= portVF.minX,
                      "shifted sheet fits horizontally: [\(shiftedSheetMinX), \(shiftedSheetMaxX)]")
                check(tp.maxY <= portVF.maxY, "parent title bar stays below menu bar: \(tp)")
            } else {
                check(false, "expected targetParentFrame for right-overflowing sheet")
            }
        } else {
            check(false, "right-overflowing fixed sheet should produce adjustment")
        }

        // 5. Real OPD2515 vector: resizable NSOpenPanel sheet caching landscape width 1059x448
        //    attached to right-aligned System Settings main window (x=86, w=754) on 840x1117 portrait
        let realParent = CGRect(x: 86, y: 512, width: 754, height: 685)
        let cachedOpenSheet = CGRect(x: -67, y: 720, width: 1059, height: 448) // overflows both sides
        if let adj = opdComputeSecondaryWindowFit(
            secondary: cachedOpenSheet,
            kind: .sheet,
            secondarySizeSettable: true,
            secondaryPosSettable: false,
            parent: realParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) {
            if let ts = adj.targetSecondaryFrame {
                check(ts.width <= portVF.width - 16 + 1, "oversized open-panel sheet shrunk to fit: \(ts)")
                check(abs(ts.width - 824) <= 1, "expected 824pt width: \(ts)")
            } else {
                check(false, "resizable oversized sheet should shrink")
            }
            if let tp = adj.targetParentFrame {
                check(tp.minX < realParent.minX, "right-biased parent shifted left to center shrunk sheet: \(tp)")
                check(tp.maxY <= portVF.maxY, "parent top edge stays within visibleFrame: \(tp)")
            } else {
                check(false, "right-biased parent should shift left for shrunk sheet")
            }
        } else {
            check(false, "cached 1059pt open-panel sheet should produce adjustment")
        }

        // 6. Bottom-overflowing attached sheet -> lift parent window without pushing title bar above menu bar
        let lowParent = CGRect(x: 43, y: 180, width: 754, height: 685)
        let lowSheet = CGRect(x: 120, y: 10, width: 600, height: 620) // minY = 10 < 80 (behind Dock)
        if let adj = opdComputeSecondaryWindowFit(
            secondary: lowSheet,
            kind: .sheet,
            secondarySizeSettable: false,
            secondaryPosSettable: false,
            parent: lowParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) {
            if let tp = adj.targetParentFrame {
                let liftedSheetMinY = lowSheet.minY + (tp.minY - lowParent.minY)
                check(liftedSheetMinY >= portVF.minY, "lifted sheet clears bottom Dock: \(liftedSheetMinY)")
                check(tp.maxY <= portVF.maxY, "lifted parent does not exceed menu bar: \(tp)")
            } else {
                check(false, "low sheet should lift parent")
            }
        } else {
            check(false, "bottom-overflowing sheet should produce adjustment")
        }

        // 7. Movable + resizable AXDialog overflowing screen -> resize & clamp directly without moving parent
        let bigDialog = CGRect(x: 500, y: 20, width: 920, height: 500)
        if let adj = opdComputeSecondaryWindowFit(
            secondary: bigDialog,
            kind: .dialog,
            secondarySizeSettable: true,
            secondaryPosSettable: true,
            parent: centeredParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) {
            check(adj.targetParentFrame == nil, "independent movable dialog should not move parent")
            if let ts = adj.targetSecondaryFrame {
                check(ts.minX >= portVF.minX && ts.maxX <= portVF.maxX, "dialog fits X: \(ts)")
                check(ts.minY >= portVF.minY && ts.maxY <= portVF.maxY, "dialog fits Y: \(ts)")
            } else {
                check(false, "movable dialog should return targetSecondaryFrame")
            }
        } else {
            check(false, "overflowing movable dialog should produce adjustment")
        }

        // 8. Standalone oversized NSOpenPanel (TextEdit Cmd+O, 1059x448) classified as .oversizedPanel,
        //    whereas normal portrait windows (754x715 System Settings) remain nil.
        let standaloneOpen = CGRect(x: 0, y: 581, width: 1059, height: 448)
        check(opdClassifySecondaryWindow(
            role: "AXWindow", subrole: "AXStandardWindow",
            isMinimized: false, isFullScreen: false,
            frame: standaloneOpen, visibleFrame: portVF
        ) == .oversizedPanel, "standalone 1059pt panel classified as oversizedPanel")
        check(opdClassifySecondaryWindow(
            role: "AXWindow", subrole: "AXStandardWindow",
            isMinimized: false, isFullScreen: false,
            frame: centeredParent, visibleFrame: portVF
        ) == nil, "normal 754pt window ignored even with frame")

        // 9. Round 2 real-hardware regression vector: macOS 27 Powerbox NSOpenPanel refuses resize
        //    below minSize (1059x448). Phase 1 requests 824x448, readback still reports (0, 535, 1059, 448).
        //    Phase 2 MUST NOT blindly shift parent by -110 into double-sided clipping (-110..949)!
        let phase1Sz = opdComputeSecondaryResizeTarget(
            secondary: CGRect(x: 0, y: 535, width: 1059, height: 448),
            secondarySizeSettable: true,
            visibleFrame: portVF
        )
        check(phase1Sz == CGSize(width: 824, height: 448), "phase 1 requests 824x448 shrink")
        let alignedOversizedSheet = CGRect(x: 0, y: 535, width: 1059, height: 448)
        let alignedParent = CGRect(x: 152, y: 401, width: 754, height: 715)
        check(opdComputeSecondaryPositionFit(
            actualSecondary: alignedOversizedSheet,
            kind: .sheet,
            secondaryPosSettable: false,
            parent: alignedParent,
            parentSizeSettable: false,
            parentPosSettable: true,
            visibleFrame: portVF
        ) == nil, "left-aligned unshrinkable 1059pt sheet keeps position instead of double-clipping")

        // Freshly opened double-clipped 1059pt sheet (-110..949) aligns cleanly to minX=0 when requested,
        // while preserving mid-pan offsets when preferLeftAlignWhenDoubleClipped == false.
        let doubleClippedSheet = CGRect(x: -110, y: 535, width: 1059, height: 448)
        let centeredDoubleParent = CGRect(x: 42, y: 401, width: 754, height: 715)
        check(opdComputeSecondaryPositionFit(
            actualSecondary: doubleClippedSheet,
            kind: .sheet,
            secondaryPosSettable: false,
            parent: centeredDoubleParent,
            parentSizeSettable: false,
            parentPosSettable: true,
            visibleFrame: portVF,
            preferLeftAlignWhenDoubleClipped: false
        ) == nil, "mid-pan double-clipped offset preserved when not fresh open")
        if let freshAdj = opdComputeSecondaryPositionFit(
            actualSecondary: doubleClippedSheet,
            kind: .sheet,
            secondaryPosSettable: false,
            parent: centeredDoubleParent,
            parentSizeSettable: false,
            parentPosSettable: true,
            visibleFrame: portVF,
            preferLeftAlignWhenDoubleClipped: true
        ), let tp = freshAdj.targetParentFrame {
            let newSheetMinX = doubleClippedSheet.minX + (tp.minX - centeredDoubleParent.minX)
            check(abs(newSheetMinX - portVF.minX) <= 1, "fresh double-clipped sheet aligns left cleanly: \(newSheetMinX)")
        } else {
            check(false, "fresh double-clipped sheet should align cleanly to left edge")
        }

        // If an unshrinkable 1059pt sheet has wasted right gap (-300..759), Phase 2 shifts it back to -219..840.
        let rightGapSheet = CGRect(x: -300, y: 535, width: 1059, height: 448)
        if let gapAdj = opdComputeSecondaryPositionFit(
            actualSecondary: rightGapSheet,
            kind: .sheet,
            secondaryPosSettable: false,
            parent: CGRect(x: -148, y: 401, width: 754, height: 715),
            parentSizeSettable: false,
            parentPosSettable: true,
            visibleFrame: portVF
        ), let tp = gapAdj.targetParentFrame {
            let newSheetMaxX = rightGapSheet.maxX + (tp.minX - (-148))
            check(abs(newSheetMaxX - portVF.maxX) <= 1, "eliminates wasted right gap: \(newSheetMaxX)")
        } else {
            check(false, "oversized sheet with wasted right gap should shift back flush to maxX")
        }

        // 10. Floating Pan HUD geometry & clamped panning for unshrinkable 1059pt sheet/panel
        check(opdComputeSecondaryPanState(secondary: inBoundsSheet, visibleFrame: portVF) == nil,
              "in-bounds 600pt sheet has no pan HUD")
        if let panLeft = opdComputeSecondaryPanState(secondary: alignedOversizedSheet, visibleFrame: portVF) {
            check(abs(panLeft.progress - 0.0) < 0.01, "left-aligned progress == 0: \(panLeft.progress)")
            check(abs(panLeft.minDeltaX - (-219.0)) <= 1.0, "minDeltaX == -219: \(panLeft.minDeltaX)")
            check(abs(panLeft.maxDeltaX - 0.0) <= 1.0, "maxDeltaX == 0: \(panLeft.maxDeltaX)")
            check(panLeft.hudFrame.minY >= alignedOversizedSheet.maxY, "HUD floats above sheet when room exists: \(panLeft.hudFrame)")
            check(panLeft.hudFrame.maxY <= portVF.maxY, "HUD stays below menu bar: \(panLeft.hudFrame)")

            // Snap right -> reveals right-side Cancel / Open buttons (sheet x = -219..840, parent x = -67)
            let snappedRightParent = opdComputePanTargetOrigin(
                currentMovableOrigin: alignedParent.origin,
                currentSecondary: alignedOversizedSheet,
                requestedDeltaX: -500, // over-request clamped cleanly to -219
                visibleFrame: portVF
            )
            check(abs(snappedRightParent.x - (-67.0)) <= 1.0, "clamped right snap moves parent to -67: \(snappedRightParent)")

            let rightAlignedSheet = CGRect(x: -219, y: 535, width: 1059, height: 448)
            if let panRight = opdComputeSecondaryPanState(secondary: rightAlignedSheet, visibleFrame: portVF) {
                check(abs(panRight.progress - 1.0) < 0.01, "right-aligned progress == 1: \(panRight.progress)")
                check(abs(panRight.maxDeltaX - 219.0) <= 1.0, "maxDeltaX == +219: \(panRight.maxDeltaX)")
            } else {
                check(false, "right-aligned 1059pt sheet should report pan state")
            }

            // Snap left -> reveals left sidebar (sheet x = 0..1059, parent x = +152)
            let snappedLeftParent = opdComputePanTargetOrigin(
                currentMovableOrigin: snappedRightParent,
                currentSecondary: rightAlignedSheet,
                requestedDeltaX: 500, // over-request clamped cleanly to +219
                visibleFrame: portVF
            )
            check(abs(snappedLeftParent.x - 152.0) <= 1.0, "clamped left snap restores parent to +152: \(snappedLeftParent)")
        } else {
            check(false, "1059pt unshrinkable sheet should produce pan state")
        }

        // High sheet touching menu bar -> HUD automatically drops below sheet
        let topSheet = CGRect(x: 0, y: 740, width: 1059, height: 448) // maxY = 1188 near 1197
        if let panTop = opdComputeSecondaryPanState(secondary: topSheet, visibleFrame: portVF) {
            check(panTop.hudFrame.maxY <= topSheet.minY, "top-hugging sheet places HUD below: \(panTop.hudFrame)")
            check(panTop.hudFrame.minY >= portVF.minY, "below HUD stays above Dock: \(panTop.hudFrame)")
        } else {
            check(false, "top-hugging 1059pt sheet should produce pan state")
        }

        // 11. Per-window minSize-rejection cooldown prevents bursty AXSize retry loops
        var cd = OPDSecondaryResizeCooldown()
        let winA: UInt = 0x1001
        let winB: UInt = 0x2002
        check(!cd.shouldSkipResize(windowKey: winA, now: 10.0), "fresh window not cooled down")
        cd.recordRejected(windowKey: winA, now: 10.0)
        check(cd.shouldSkipResize(windowKey: winA, now: 10.5, cooldown: 2.0), "rejected window skipped inside cooldown")
        check(!cd.shouldSkipResize(windowKey: winB, now: 10.5, cooldown: 2.0), "different window unaffected")
        check(!cd.shouldSkipResize(windowKey: winA, now: 12.1, cooldown: 2.0), "cooldown expires after 2s")
        cd.pruneExpired(now: 12.1, cooldown: 2.0)
        check(!cd.shouldSkipResize(windowKey: winA, now: 12.1, cooldown: 2.0), "pruned entry cleared")
        cd.recordRejected(windowKey: winA, now: 20.0)
        cd.reset()
        check(!cd.shouldSkipResize(windowKey: winA, now: 20.1, cooldown: 2.0), "reset clears cooldown")

        // 12. Multi-display scoping: oversized 1059pt panel on built-in portrait display stays eligible
        //     both left-aligned and right-panned, while a 1400pt window on external DP is excluded.
        let builtinPortFrame = CGRect(x: 1920, y: 0, width: 840, height: 1260)
        let extPanel = CGRect(x: 200, y: 100, width: 1400, height: 900)
        let builtinOpenLeft = CGRect(x: 1920, y: 447, width: 1059, height: 448)
        let builtinOpenRight = CGRect(x: 1701, y: 447, width: 1059, height: 448)
        check(!opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: extPanel, builtinScreenFrame: builtinPortFrame),
              "1400pt window on external DP must not trigger portrait oversized-panel guard")
        check(opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: builtinOpenLeft, builtinScreenFrame: builtinPortFrame),
              "left-aligned 1059pt panel on built-in portrait display remains eligible")
        check(opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: builtinOpenRight, builtinScreenFrame: builtinPortFrame),
              "right-panned 1059pt panel on built-in portrait display remains eligible")

        // 13. Menu bar metrics use chassis shell temperature (never die temperature)
        check(opdFormatMenuBarMetricsTitle(
            showMenuBarMetrics: true,
            kernelAvailable: true,
            powerMw: -4200,
            shellTempValid: true,
            shellTempC: 36.2
        ) == "4.2W · 36°C", "valid shell temp formats power and shell degC")
        check(opdFormatMenuBarMetricsTitle(
            showMenuBarMetrics: true,
            kernelAvailable: true,
            powerMw: 3800,
            shellTempValid: true,
            shellTempC: 35.8
        ) == "3.8W · 36°C", "shell temp rounds to nearest integer degree")
        check(opdFormatMenuBarMetricsTitle(
            showMenuBarMetrics: true,
            kernelAvailable: true,
            powerMw: 3800,
            shellTempValid: false,
            shellTempC: 78.0
        ) == "3.8W", "invalid shell temp omits temperature instead of falling back to die temp")
        check(opdFormatMenuBarMetricsTitle(
            showMenuBarMetrics: true,
            kernelAvailable: true,
            powerMw: 3800,
            shellTempValid: true,
            shellTempC: 4.9
        ) == "3.8W", "sub-5C out-of-range shell temp omitted")
        check(opdFormatMenuBarMetricsTitle(
            showMenuBarMetrics: true,
            kernelAvailable: true,
            powerMw: 3800,
            shellTempValid: true,
            shellTempC: .nan
        ) == "3.8W", "NaN shell temp omitted")
        check(opdFormatMenuBarMetricsTitle(
            showMenuBarMetrics: false,
            kernelAvailable: true,
            powerMw: 3800,
            shellTempValid: true,
            shellTempC: 36.0
        ) == "", "hidden menu bar metrics returns empty string")
        check(opdFormatMenuBarMetricsTitle(
            showMenuBarMetrics: true,
            kernelAvailable: false,
            powerMw: 3800,
            shellTempValid: true,
            shellTempC: 36.0
        ) == "", "unavailable kernel returns empty string")
    }
}
