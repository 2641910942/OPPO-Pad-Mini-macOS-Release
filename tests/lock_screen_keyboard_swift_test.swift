// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDLockScreenPolicyCore.swift +
// OPDLockScreenKeyboardCore.swift (both compiled into this binary):
//   1. Lock-screen mode mapping (docked preference falls back to split, floating is kept)
//   2. Lock-screen toggle geometry (above the split band, inside the screen, rotation-safe)
//   3. Direct-touch rects: split keeps the central password channel clear and
//      keeps the toggle tappable even when it sits 8 pt above the wing
//   4. Floating mode publishes keyboard + toggle as primary/secondary
//   5. Hidden state publishes only the toggle
//   6. Repeated lock notification never collapses an expanded keyboard
//   7. Host reconcile: a wake without a lock never keeps the keyboard hosted;
//      failed lock-space attach never publishes visible state
//   8. Login-window auto-popup policy: root sessions never auto-summon, only
//      the toggle expands the keyboard
//   9. Lock entry policy: OPDUnlock off / native-Aqua opt-in hosts the keyboard in the
//      native lock space; OPDUnlock on keeps it out
//  10. Lock routing: OPDUnlock on switches to the login window; an unresolved
//      AuthDB answer blocks hosting (fail closed); an already-hosted keyboard survives
//  11. Login-window AuthDB state: only a confirmed-off daemon lets the root
//      session host; unresolved/queryFailed never host (fail closed)
//  12. Wake lock policy: an unreadable or off-console lock state never routes
//      into the lock space
//  13. A popover that touches neither split wing joins the nearer wing, so the
//      central password channel is never covered

import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func checkRect(_ a: CGRect, _ b: CGRect, tol: CGFloat = 1.0, _ msg: String, file: StaticString = #file, line: UInt = #line) {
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
struct LockScreenKeyboardSwiftTest {
    static func main() {
        // Keep this list, the suite count and the PASS line's suite names in
        // sync — the count is derived from the list, the names stay manual
        // (grep-able in CI logs).
        let suites: [() -> Void] = [
            testModeMapping,
            testToggleGeometry,
            testDirectTouchSplit,
            testDirectTouchFloating,
            testHiddenTouchRects,
            testNotificationActions,
            testAttachVisibilityPolicy,
            testHostReconcile,
            testLoginWindowAutoPopupPolicy,
            testLockEntryPolicy,
            testLockRouting,
            testLoginWindowAuthDBState,
            testWakeLockPolicy,
            testPopoverMerge,
            testPinEntryBuffer,
            testPinLengthNormalization,
            testUnlockStatusParse,
            testUnlockModeFallback,
            testVerifyErrorRouting,
            testSurfaceState,
            testFloatingSurfaceGeometry,
            testFieldGesture,
            testAsciiHidMap,
            testLockDesktopGridSuppression,
            testNativeLockPopoverPrefsPolicy,
            testRootLoginWindowDisablesPin,
            testUserLockKeyboardStyleAndPinOptOut,
            testVerifyOutcomeAndUnlockStatePolicies,
            testPasswordInjectionGuardAndHidQueue,
        ]
        suites.forEach { $0() }

        if failures > 0 {
            fputs("FAILED: lock_screen_keyboard_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        let names = "mode-mapping + toggle-geometry + split-touch + floating-touch + hidden-touch + notifications + host-reconcile + attach-visibility + loginwindow-auto-popup + lock-entry-policy + lock-routing + loginwindow-authdb-state + wake-lock-policy + popover-merge + pin-entry-buffer + pin-length-normalization + unlock-status-parse + unlock-mode-fallback + verify-error-routing + surface-state + floating-surface-geometry + field-gesture + ascii-hid-map + lock-desktop-grid-suppression + native-lock-popover-prefs + root-loginwindow-qwerty-only + lock-style-and-pin-opt-out + verify-outcome-and-unlock-state + injection-guard-and-hid-queue"
        print("PASS: lock_screen_keyboard_swift_test (\(suites.count)/\(suites.count) suites: \(names))")
    }

    private static func testModeMapping() {
        // OPDKeyboardPresentationMode raw values: docked = 0, floating = 1, split = 2.
        check(OPDLockScreenKeyboardMode.resolved(desktopMode: 0) == .split,
              "docked desktop preference must fall back to split in the lock screen")
        check(OPDLockScreenKeyboardMode.resolved(desktopMode: 1) == .floating,
              "floating desktop preference is kept in the lock screen")
        check(OPDLockScreenKeyboardMode.resolved(desktopMode: 2) == .split,
              "split desktop preference stays split in the lock screen")
    }

    private static func testToggleGeometry() {
        let landscape = CGRect(x: 0, y: 0, width: 1008, height: 672)
        let toggle = OPDLockScreenKeyboardGeometry.toggleRect(in: landscape)
        check(toggle.width == 48 && toggle.height == 48, "toggle must be 48x48")
        check(landscape.contains(toggle), "toggle must be fully inside the screen")
        // Split band: y 4 .. 4 + 269; toggle stacks 8 pt above it.
        check(toggle.minY == 4 + 269 + 8, "toggle sits 8 pt above the split band, got \(toggle.minY)")

        let portrait = CGRect(x: 0, y: 0, width: 672, height: 1008)
        let pToggle = OPDLockScreenKeyboardGeometry.toggleRect(in: portrait)
        check(portrait.contains(pToggle), "portrait toggle must be inside the screen")
        // Portrait split band: min(344, 1008*0.40=403.2) = 344.
        check(pToggle.minY == 4 + 344 + 8, "portrait toggle sits above the 344 pt band, got \(pToggle.minY)")
    }

    private static func testDirectTouchSplit() {
        let screen = CGRect(x: 0, y: 0, width: 1008, height: 672)
        let keyboard = CGRect(x: 0, y: 4, width: 1008, height: 269)
        // Wings with the 260 pt lock-screen channel: 0..374 and 634..1008.
        let left = CGRect(x: 0, y: 4, width: 374, height: 269)
        let right = CGRect(x: 634, y: 4, width: 374, height: 269)
        let toggle = OPDLockScreenKeyboardGeometry.toggleRect(in: screen)
        // The toggle is 8 pt above the wing, so it does not intersect it.
        check(!toggle.intersects(left), "precondition: toggle sits above the wing")

        let rects = OPDLockScreenKeyboardGeometry.directTouchRects(
            keyboardFrame: keyboard, mode: .split, wings: (left, right), toggleFrame: toggle)
        check(rects.primary.contains(toggle), "toggle must be tappable while the split keyboard is shown")
        check(rects.primary.contains(left), "left wing must remain tappable")
        checkRect(rects.secondary, right, "right wing must be published as the secondary rect")
        // The password channel stays clear: no rect covers the screen center.
        let center = CGPoint(x: 504, y: 140)
        check(!rects.primary.contains(center) && !rects.secondary.contains(center),
              "central password channel must not be covered by a direct-touch rect")
    }

    private static func testDirectTouchFloating() {
        let keyboard = CGRect(x: 666, y: 40, width: 334, height: 334)
        let toggle = CGRect(x: 8, y: 281, width: 48, height: 48)
        let rects = OPDLockScreenKeyboardGeometry.directTouchRects(
            keyboardFrame: keyboard, mode: .floating, wings: nil, toggleFrame: toggle)
        checkRect(rects.primary, keyboard, "floating keyboard is the primary rect")
        checkRect(rects.secondary, toggle, "toggle must stay tappable in floating mode")
    }

    private static func testHiddenTouchRects() {
        let toggle = CGRect(x: 8, y: 281, width: 48, height: 48)
        let rects = OPDLockScreenKeyboardGeometry.hiddenDirectTouchRects(toggleFrame: toggle)
        checkRect(rects.primary, toggle, "hidden keyboard publishes only the toggle")
        check(rects.secondary.isEmpty, "hidden keyboard clears the secondary rect")

        let none = OPDLockScreenKeyboardGeometry.hiddenDirectTouchRects(toggleFrame: nil)
        check(none.primary.isEmpty && none.secondary.isEmpty,
              "no toggle means no direct-touch rects at all")
    }

    private static func testNotificationActions() {
        check(OPDLockScreenNotificationAction.onLocked(alreadyActive: false) == .enter,
              "first lock notification enters the lock space")
        check(OPDLockScreenNotificationAction.onLocked(alreadyActive: true) == .alreadyActive,
              "repeated lock notification must not collapse the expanded keyboard")
    }

    private static func testHostReconcile() {
        // A wake without a lock must never keep the desktop keyboard hosted in the
        // private lock space: that silently swallows double-tap summoning.
        check(OPDLockScreenHostReconcile.shouldLeave(lockActive: true, onConsole: true, screenIsLocked: false),
              "an on-console unlocked session must tear a stale lock-space host down")
        check(!OPDLockScreenHostReconcile.shouldLeave(lockActive: true, onConsole: true, screenIsLocked: true),
              "a still-locked session keeps the lock-space host")
        check(!OPDLockScreenHostReconcile.shouldLeave(lockActive: true, onConsole: false, screenIsLocked: false),
              "an off-console session must not be treated as unlocked desktop")
        check(!OPDLockScreenHostReconcile.shouldLeave(lockActive: false, onConsole: true, screenIsLocked: false),
              "desktop sessions without a lock host are untouched")
    }

    private static func testAttachVisibilityPolicy() {
        check(OPDLockScreenVisibilityPolicy.shouldCommitVisible(lockActive: true, attach: .attached),
              "attached lock keyboard may become visible")
        check(!OPDLockScreenVisibilityPolicy.shouldCommitVisible(lockActive: true, attach: .failed),
              "failed lock-space attach must never publish visible state")
        check(OPDLockScreenVisibilityPolicy.shouldCommitVisible(lockActive: false, attach: .failed),
              "desktop path is unaffected by the lock-space attach result")
    }

    private static func testLoginWindowAutoPopupPolicy() {
        // Root login-window host: no focus, SecureEventInput or double-tap auto-summon.
        check(!OPDLockScreenAutoPopupPolicy.effective(configured: true, isLoginWindowSession: true),
              "root login-window session must never auto-summon the keyboard")
        check(!OPDLockScreenAutoPopupPolicy.effective(configured: false, isLoginWindowSession: true),
              "root login-window session stays off even if configured off")
        check(OPDLockScreenAutoPopupPolicy.effective(configured: true, isLoginWindowSession: false),
              "logged-in session keeps the user's auto-popup preference")
        check(!OPDLockScreenAutoPopupPolicy.effective(configured: false, isLoginWindowSession: false),
              "logged-in session keeps an explicit opt-out")
        check(!OPDLockScreenAutoPopupPolicy.shouldPersist(isLoginWindowSession: true),
              "root session overrides must not be written to the user's defaults domain")
        check(OPDLockScreenAutoPopupPolicy.shouldPersist(isLoginWindowSession: false),
              "logged-in session persists its preferences normally")
    }
    private static func testLockEntryPolicy() {
        // Review finding 1: a user without OPDUnlock (and without the opt-in, which is
        // only shown while OPDUnlock is enabled) must get the native lock-screen keyboard.
        check(OPDLockScreenKeyboardEntryPolicy.shouldEnterNativeLockSpace(preferNativeAqua: false, authdbEnabled: false) == true,
              "OPDUnlock off must host the keyboard in the native lock space")
        check(OPDLockScreenKeyboardEntryPolicy.shouldEnterNativeLockSpace(preferNativeAqua: true, authdbEnabled: false) == true,
              "native-Aqua opt-in hosts the keyboard even when OPDUnlock is off")
        // Review finding 2 (desktop half): with OPDUnlock on the lock switches to its
        // login window, where OPDUnlockPlugin draws the only keyboard.
        check(OPDLockScreenKeyboardEntryPolicy.shouldEnterNativeLockSpace(preferNativeAqua: true, authdbEnabled: true) == true,
              "native-Aqua opt-in wins over an enabled OPDUnlock")
        check(OPDLockScreenKeyboardEntryPolicy.shouldEnterNativeLockSpace(preferNativeAqua: false, authdbEnabled: true) == false,
              "OPDUnlock on keeps our keyboard out of the native lock space")
        check(OPDLockScreenKeyboardEntryPolicy.shouldEnterNativeLockSpace(preferNativeAqua: false, authdbEnabled: nil) == nil,
              "unknown AuthDB state is reported as unknown, not guessed off")
        check(OPDLockScreenKeyboardEntryPolicy.shouldEnterNativeLockSpace(preferNativeAqua: true, authdbEnabled: nil) == true,
              "native-Aqua opt-in needs no AuthDB answer")
    }

    // Second review, P0-1: with OPDUnlock on (and no opt-in) a lock must reach
    // the OPDUnlock login window.
    private static func testLockRouting() {
        let switched = OPDLockKeyboardRoutingPolicy.onSessionLocked(
            preferNativeAqua: false, authdbEnabled: true, alreadyHosted: false)
        check(switched == .switchToLoginWindow,
              "OPDUnlock on: the lock must be handed to the OPDUnlock login window")
        check(OPDLockKeyboardRoutingPolicy.onSessionLocked(
            preferNativeAqua: false, authdbEnabled: true, alreadyHosted: true) == .switchToLoginWindow,
              "OPDUnlock on: a repeated lock notification is still handed over")
        check(OPDLockKeyboardRoutingPolicy.onSessionLocked(
            preferNativeAqua: false, authdbEnabled: false, alreadyHosted: false) == .hostInNativeLockSpace,
              "OPDUnlock off: host the keyboard in the native lock space")
        check(OPDLockKeyboardRoutingPolicy.onSessionLocked(
            preferNativeAqua: false, authdbEnabled: nil, alreadyHosted: false) == .blocked,
              "unknown AuthDB state: fail closed, never host the keyboard")
        check(OPDLockKeyboardRoutingPolicy.onSessionLocked(
            preferNativeAqua: false, authdbEnabled: false, alreadyHosted: true) == .alreadyHosted,
              "a repeated lock notification must not collapse an expanded keyboard")
        check(OPDLockKeyboardRoutingPolicy.onSessionLocked(
            preferNativeAqua: true, authdbEnabled: true, alreadyHosted: true) == .alreadyHosted,
              "native-Aqua opt-in with the keyboard already hosted is a no-op")
        check(OPDLockKeyboardRoutingPolicy.onSessionLocked(
            preferNativeAqua: false, authdbEnabled: nil, alreadyHosted: true) == .alreadyHosted,
              "unknown AuthDB state never collapses a keyboard that is already hosted")
        check(OPDLockKeyboardRoutingPolicy.onSessionLocked(
            preferNativeAqua: true, authdbEnabled: true, alreadyHosted: false) == .hostInNativeLockSpace,
              "native-Aqua opt-in hosts the keyboard even with OPDUnlock on")
    }

    // Second review, P0-2: the root session may host the keyboard only once the
    // daemon state is a confirmed "off".
    private static func testLoginWindowAuthDBState() {
        check(!OPDLoginWindowAuthDBState.unresolved.hostsKeyboard,
              "the root session must not host the keyboard before the daemon answered")
        check(!OPDLoginWindowAuthDBState.queryFailed.hostsKeyboard,
              "the root session must not host the keyboard when the installed daemon did not answer")
        check(OPDLoginWindowAuthDBState.confirmedOff.hostsKeyboard,
              "a confirmed-off daemon lets the root session host the keyboard")
        check(!OPDLoginWindowAuthDBState.confirmedOn.hostsKeyboard,
              "a confirmed-on daemon keeps the root session out of the lock space")
        check(OPDLoginWindowAuthDBState.afterReply(replied: false, daemonInstalled: false, authdbEnabled: false) == .confirmedOff,
              "a daemon that is not installed counts as confirmed off")
        check(OPDLoginWindowAuthDBState.afterReply(replied: false, daemonInstalled: true, authdbEnabled: false) == .queryFailed,
              "an installed daemon that did not answer is a failed query, not off")
        check(OPDLoginWindowAuthDBState.afterReply(replied: true, daemonInstalled: true, authdbEnabled: true) == .confirmedOn,
              "a reply with AuthDB on is confirmed on")
        check(OPDLoginWindowAuthDBState.afterReply(replied: true, daemonInstalled: true, authdbEnabled: false) == .confirmedOff,
              "a reply with AuthDB off is confirmed off")
    }

    // Second review, P1: an unreadable lock state after a display wake must not
    // put the keyboard into the lock space.
    private static func testWakeLockPolicy() {
        check(OPDWakeLockPolicy.action(for: .unknown) == .none,
              "unreadable lock state after wake must not route the keyboard")
        check(OPDWakeLockPolicy.action(for: .valid(onConsole: true, screenIsLocked: true)) == .routeAsLocked,
              "a verifiably locked session after wake routes the keyboard as for a lock")
        check(OPDWakeLockPolicy.action(for: .valid(onConsole: true, screenIsLocked: false)) == .leaveLockSpace,
              "a verifiably unlocked session after wake tears the stale host down")
        check(OPDWakeLockPolicy.action(for: .valid(onConsole: false, screenIsLocked: true)) == .none,
              "an off-console lock snapshot is not ours to act on")
        check(OPDWakeLockPolicy.action(for: .valid(onConsole: false, screenIsLocked: false)) == .none,
              "an off-console unlock snapshot is not ours to act on")
    }

    private static func testPopoverMerge() {
        // Review finding 3: the popover sits 4 pt above the keyboard and touches neither
        // wing. Before the fix it was always folded into the left wing, so the left
        // union crossed the 260 pt channel and swallowed taps meant for the right wing.
        let left = CGRect(x: 0, y: 4, width: 374, height: 269)
        let right = CGRect(x: 634, y: 4, width: 374, height: 269)
        let rects = OPDDirectTouchRects(primary: left, secondary: right)
        // Same numbers as the split suite above; neither wing covers the screen centre.
        let center = CGPoint(x: 504, y: 140)
        check(!rects.primary.contains(center) && !rects.secondary.contains(center),
              "precondition: wings leave the central password channel clear")

        // A popover over the right wing (midX 640): the nearer wing is the right one.
        let overRight = CGRect(x: 560, y: 281, width: 200, height: 44)
        let rightJoined = OPDLockScreenKeyboardGeometry.mergingPopover(into: rects, popoverFrame: overRight)
        checkRect(rightJoined.primary, left, "left wing must stay untouched when the popover is nearer the right wing")
        checkRect(rightJoined.secondary, right.union(overRight), "popover over the right wing joins the right wing")
        check(!rightJoined.primary.contains(center),
              "a right-side popover must not make the left rect cross the central channel")

        // A popover over the left wing (midX 184): the nearer wing is the left one.
        let overLeft = CGRect(x: 84, y: 281, width: 200, height: 44)
        let leftJoined = OPDLockScreenKeyboardGeometry.mergingPopover(into: rects, popoverFrame: overLeft)
        checkRect(leftJoined.primary, left.union(overLeft), "popover over the left wing joins the left wing")
        checkRect(leftJoined.secondary, right, "right wing must stay untouched when the popover is nearer the left wing")
        check(!leftJoined.secondary.contains(center),
              "a left-side popover must not make the right rect cross the central channel")

        // No secondary rect (floating keyboard or hidden keyboard): fold into primary.
        let floating = OPDDirectTouchRects(primary: CGRect(x: 666, y: 40, width: 334, height: 334), secondary: .zero)
        let pf = CGRect(x: 700, y: 378, width: 200, height: 44)
        let only = OPDLockScreenKeyboardGeometry.mergingPopover(into: floating, popoverFrame: pf)
        checkRect(only.primary, floating.primary.union(pf), "without a secondary rect the popover joins the primary rect")
        check(only.secondary.isEmpty, "without a secondary rect the popover must not create one")

        // A popover that intersects a wing still joins that wing directly.
        let touching = CGRect(x: 300, y: 260, width: 80, height: 40)
        let touchJoined = OPDLockScreenKeyboardGeometry.mergingPopover(into: rects, popoverFrame: touching)
        checkRect(touchJoined.primary, left.union(touching), "a popover intersecting the left wing joins it")
    }

    // MARK: - Lock-screen PIN entry

    private static func testPinEntryBuffer() {
        let buf = OPDLockPinEntryBuffer(pinLength: 6)
        check(buf.digits.isEmpty && !buf.isFull, "fresh buffer is empty")

        // Digits append one by one; the 6th fills the buffer and auto-submits.
        var cur = buf
        var submitted = false
        for (i, d) in ["1", "2", "3", "4", "5", "6"].enumerated() {
            check(cur.action(forTap: .digit(d)) == .appendDigit(d),
                  "digit tap appends")
            let (next, submits) = cur.applying(.appendDigit(d))
            check(next.digits == String(cur.digits) + d, "digit \(d) is appended")
            cur = next
            if i < 5 {
                check(!submits, "no submit before the buffer is full")
            } else {
                submitted = submits
            }
        }
        check(cur.isFull && submitted, "filling the buffer flags auto-submit")

        // A digit tap on a full buffer is a no-op (the submit is already out).
        check(cur.action(forTap: .digit("7")) == .none,
              "digit tap on a full buffer must be ignored")

        // Delete works on a non-empty buffer and is a no-op on an empty one.
        check(cur.action(forTap: .delete) == .delete, "delete on a non-empty buffer deletes")
        let (afterDel, delSubmits) = cur.applying(.delete)
        check(afterDel.digits == "12345" && !delSubmits, "delete removes the last digit without submitting")
        let empty = OPDLockPinEntryBuffer(pinLength: 4, digits: "")
        check(empty.action(forTap: .delete) == .none, "delete on an empty buffer must be ignored")

        // afterReject resets for the next attempt.
        let rejected = OPDLockPinEntryBuffer(pinLength: 4, digits: "9876")
        let fresh = rejected.afterReject()
        check(fresh.digits.isEmpty && fresh.pinLength == 4, "afterReject clears digits and keeps the length")

        // Keypad digits enumeration covers 1-9 then 0.
        let keys = OPDLockPinEntryKey.digitKeys()
        check(keys.map { if case .digit(let d) = $0 { return d } else { return "?" } } == ["1","2","3","4","5","6","7","8","9","0"],
              "digitKeys enumerates 1-9 then 0")
    }

    private static func testPinLengthNormalization() {
        // OPDKeyboardPresentationMode-style raw prefs arrive unclamped: the
        // pure core owns the 4...8 range so every entry point shares it.
        check(OPDLockPinEntryBuffer.normalizePinLength(0) == 4, "too-small lengths clamp to 4")
        check(OPDLockPinEntryBuffer.normalizePinLength(3) == 4, "below-range lengths clamp to 4")
        check(OPDLockPinEntryBuffer.normalizePinLength(4) == 4, "4 stays 4")
        check(OPDLockPinEntryBuffer.normalizePinLength(6) == 6, "6 stays 6")
        check(OPDLockPinEntryBuffer.normalizePinLength(8) == 8, "8 stays 8")
        check(OPDLockPinEntryBuffer.normalizePinLength(9) == 8, "above-range lengths clamp to 8")
        check(OPDLockPinEntryBuffer.normalizePinLength(Int.min) == 4, "Int.min clamps to 4")
        check(OPDLockPinEntryBuffer.normalizePinLength(Int.max) == 8, "Int.max clamps to 8")
        // A shorter buffer than the digits already held truncates to the tail.
        let shrunk = OPDLockPinEntryBuffer(pinLength: 4, digits: "123456")
        check(shrunk.digits == "3456", "shrinking the length keeps the newest digits")
    }

    private static func testUnlockStatusParse() {
        // nil (daemon down / RPC failure) forces the native-password fallback.
        let down = OPDLockUnlockStatus.parse(nil)
        check(down.forceNativePassword, "a nil daemon reply must force the native password mode")
        check(down.vaultCorrupt, "a nil daemon reply marks the vault unusable")

        // A normal snapshot maps field-for-field.
        let ok = OPDLockUnlockStatus.parse([
            "username": "macos",
            "pinEnabled": true,
            "pinLength": 6,
            "patternEnabled": true,
            "defaultMode": "pattern",
            "hidePattern": true,
            "failCount": 2,
            "cooldownRemaining": 30,
            "triesUntilNextLock": 3,
            "forceNativePassword": false,
            "vaultCorrupt": false,
        ])
        check(ok.username == "macos", "username parses")
        check(ok.pinEnabled && ok.patternEnabled, "pin/pattern enabled flags parse")
        check(ok.pinLength == 6, "pinLength parses")
        check(ok.defaultMode == "pattern", "defaultMode parses")
        check(ok.hidePattern, "hidePattern parses")
        check(ok.failCount == 2 && ok.cooldownRemaining == 30 && ok.triesUntilNextLock == 3,
              "lockout counters parse")
        check(!ok.forceNativePassword && !ok.vaultCorrupt, "a healthy snapshot stays on the vault surfaces")

        // Malformed values fall back to defaults instead of crashing.
        let junk = OPDLockUnlockStatus.parse([
            "pinLength": "not-a-number",
            "pinEnabled": "yes",
            "defaultMode": 42,
        ])
        check(junk.pinLength == 4, "a non-integer pinLength falls back to 4")
        check(!junk.pinEnabled, "a non-boolean pinEnabled falls back to false")
        check(junk.defaultMode == "pin", "a non-string defaultMode falls back to pin")

        // A vault with neither surface enabled forces the native password.
        let disabled = OPDLockUnlockStatus.parse(["pinEnabled": false, "patternEnabled": false])
        check(disabled.forceNativePassword, "no PIN and no pattern forces the native password")
    }

    private static func testUnlockModeFallback() {
        // The daemon default wins when its surface is enabled.
        check(OPDLockUnlockMode.initial(defaultMode: "pattern", pinEnabled: true, patternEnabled: true) == .pattern,
              "defaultMode pattern wins when patterns are enabled")
        check(OPDLockUnlockMode.initial(defaultMode: "pin", pinEnabled: true, patternEnabled: true) == .pin,
              "defaultMode pin wins when PIN is enabled")
        // A default whose surface is disabled falls through to the enabled one.
        check(OPDLockUnlockMode.initial(defaultMode: "pattern", pinEnabled: true, patternEnabled: false) == .pin,
              "a pattern default with patterns disabled falls back to PIN")
        // Unknown defaults land on PIN when enabled, else pattern, else password.
        check(OPDLockUnlockMode.initial(defaultMode: "bogus", pinEnabled: true, patternEnabled: false) == .pin,
              "an unknown default with PIN enabled lands on PIN")
        check(OPDLockUnlockMode.initial(defaultMode: "bogus", pinEnabled: false, patternEnabled: true) == .pattern,
              "an unknown default with only patterns lands on pattern")
        check(OPDLockUnlockMode.initial(defaultMode: "bogus", pinEnabled: false, patternEnabled: false) == .password,
              "no surfaces at all lands on the native password mode")
        // A bruteforce tier that forced the native password wins over every
        // default: landing on PIN would burn one attempt for nothing.
        check(OPDLockUnlockMode.initial(defaultMode: "pin", pinEnabled: true, patternEnabled: true,
                                        forceNative: true) == .password,
              "a forced-native tier overrides the daemon default")
    }

    private static func testVerifyErrorRouting() {
        // The controller seam: a nil reply (dead daemon socket) must route to
        // the dedicated unreachable banner, not the generic retry.
        check(OPDLockVerifyErrorRouting.errorCode(reply: nil, reportedError: nil) == "daemon_unreachable",
              "a nil reply with no reported error is daemon_unreachable")
        // An error the daemon reported wins as-is.
        check(OPDLockVerifyErrorRouting.errorCode(reply: ["ok": false], reportedError: "wrong_secret") == "wrong_secret",
              "the daemon's own error code is passed through")
        check(OPDLockVerifyErrorRouting.errorCode(reply: ["ok": false], reportedError: "locked_out") == "locked_out",
              "lockout errors pass through")
        // A present reply with no error field is success (nil code).
        check(OPDLockVerifyErrorRouting.errorCode(reply: ["ok": true], reportedError: nil) == nil,
              "a successful reply carries no error code")
        // A nil reply never masks a reported error, and a present reply
        // never fabricates one.
        check(OPDLockVerifyErrorRouting.errorCode(reply: nil, reportedError: "helper_unrecognised") == "helper_unrecognised",
              "a reported error wins even when the reply is nil")
    }

    private static func testSurfaceState() {
        // The toggle capsule expands from collapsed to the daemon-preferred
        // surface and folds any expanded surface back down.
        check(OPDLockUnlockSurfaceState.toggled(.collapsed, preferred: .pin) == .pin,
              "a collapsed surface expands to the pin pad when PIN is preferred")
        check(OPDLockUnlockSurfaceState.toggled(.collapsed, preferred: .password) == .qwerty,
              "a collapsed surface expands to the QWERTY grid when the password is preferred")
        check(OPDLockUnlockSurfaceState.toggled(.pin, preferred: .pin) == .collapsed,
              "an expanded pin surface folds back to collapsed")
        check(OPDLockUnlockSurfaceState.toggled(.qwerty, preferred: .pin) == .collapsed,
              "an expanded qwerty surface folds back to collapsed")
        // The double tap on the native field summons the pin pad; the single
        // tap stays with the native field.
        check(OPDLockUnlockSurfaceState.summonedByFieldGesture(.doubleTap) == .pin,
              "a double tap on the field summons the pin pad")
        check(OPDLockUnlockSurfaceState.summonedByFieldGesture(.singleTap) == nil,
              "a single tap on the field summons nothing")
    }

    private static func testFloatingSurfaceGeometry() {
        // 1008×672 panel: native password box sits at y ~44..84 from bottom,
        // clock sits at y ~500..650. The floating band spans y 96..492 —
        // anchored cleanly above the password box (covering the avatar cleanly)
        // and well below the clock.
        let sf = CGRect(x: 0, y: 0, width: 1008, height: 672)
        let band = OPDLockUnlockSurfaceGeometry.floatingBand(in: sf)
        checkRect(band, CGRect(x: 0, y: 92, width: 1008, height: 400), tol: 0.5,
                  "the floating band spans the open area above the password field and below the clock")

        // Native password field hit rect sits centred near the bottom and never
        // overlaps the floating band.
        let fieldHit = OPDLockUnlockSurfaceGeometry.nativePasswordFieldHitRect(in: sf)
        check(fieldHit.contains(CGPoint(x: 504, y: 66)),
              "the native password field centre falls inside its double-tap hit rect")
        check(!fieldHit.intersects(band),
              "the password field hit rect must stay strictly below the floating band")

        // The PIN popover sits centred in the band, anchored directly above the password field.
        let pad = OPDLockUnlockSurfaceGeometry.pinPadFrame(in: sf, padSize: CGSize(width: 276, height: 356))
        checkRect(pad, CGRect(x: 366, y: 92, width: 276, height: 356), tol: 0.5,
                  "the pin popover centres horizontally directly above the password field")

        // The compact floating QWERTY popover anchors at the band floor, centred.
        let kb = OPDLockUnlockSurfaceGeometry.qwertyFrame(keyboardSize: CGSize(width: 348, height: 226), in: sf)
        checkRect(kb, CGRect(x: 330, y: 92, width: 348, height: 226), tol: 0.5,
                  "the qwerty popover centres horizontally directly above the password field")

        // Direct-touch rects publish the surface as primary and the toggle as
        // secondary (never a giant bounding-box union across the screen).
        let toggle = CGRect(x: 8, y: 281, width: 48, height: 48)
        let rects = OPDLockUnlockSurfaceGeometry.floatingDirectTouchRects(
            surfaceFrame: pad, toggleFrame: toggle)
        checkRect(rects.primary, pad, tol: 0.5,
                  "the floating surface is the primary direct-touch rect")
        checkRect(rects.secondary, toggle, tol: 0.5,
                  "the toggle capsule is the secondary direct-touch rect")
        check(!rects.primary.contains(CGPoint(x: 504, y: 66)) && !rects.secondary.contains(CGPoint(x: 504, y: 66)),
              "the native password field stays outside the direct-touch rects")

        // Portrait 672×1008: native password pill sits higher from the bottom
        // edge (~120 pt top), so fieldTop, floatingBand, and hit rect all lift
        // cleanly above it while keeping the unified morph stage centred.
        let portrait = CGRect(x: 0, y: 0, width: 672, height: 1008)
        let pBand = OPDLockUnlockSurfaceGeometry.floatingBand(in: portrait)
        check(pBand.minY >= 134,
              "portrait floating band must clear the higher portrait native password box (got \(pBand.minY))")
        let pFieldHit = OPDLockUnlockSurfaceGeometry.nativePasswordFieldHitRect(in: portrait)
        check(pFieldHit.contains(CGPoint(x: 336, y: 102)),
              "portrait native password field centre falls inside its double-tap hit rect")
        check(!pFieldHit.intersects(pBand),
              "portrait password field hit rect must stay strictly below the floating band")
        let pPin = OPDLockUnlockSurfaceGeometry.pinPadFrame(in: portrait, padSize: CGSize(width: 264, height: 344))
        check(pPin.minY == pBand.minY && pPin.maxY <= pBand.maxY,
              "portrait PIN popover clears the password box and stays below the clock")
        let pStage = OPDLockUnlockSurfaceGeometry.stageFrame(in: portrait, stageSize: CGSize(width: 368, height: 372), bottomBleed: 8)
        checkRect(pStage, CGRect(x: 152, y: pBand.minY - 8, width: 368, height: 372), tol: 0.5,
                  "portrait unified Liquid Glass morph stage pins the arrow bottom bleed to the band floor")
    }

    private static func testFieldGesture() {
        let p0 = CGPoint(x: 500, y: 310)
        // Two taps close in time and place = double tap.
        check(OPDLockFieldGesture.classify(lastTapAt: 10.0, now: 10.2, lastPoint: p0, point: p0) == .doubleTap,
              "two nearby taps within the interval classify as a double tap")
        // Slow second tap = single.
        check(OPDLockFieldGesture.classify(lastTapAt: 10.0, now: 10.9, lastPoint: p0, point: p0) == .singleTap,
              "a slow second tap classifies as a single tap")
        // Far-apart taps = single.
        check(OPDLockFieldGesture.classify(
            lastTapAt: 10.0, now: 10.2, lastPoint: p0, point: CGPoint(x: 500, y: 100)) == .singleTap,
              "a distant second tap classifies as a single tap")
        // First tap ever = single.
        check(OPDLockFieldGesture.classify(lastTapAt: nil, now: 10.2, lastPoint: nil, point: p0) == .singleTap,
              "the first tap has no history and classifies as a single tap")
        // Out-of-order / negative timestamps (cross-thread touch edge delivery) = single.
        check(OPDLockFieldGesture.classify(lastTapAt: 10.2, now: 10.1, lastPoint: p0, point: p0) == .singleTap,
              "an out-of-order earlier timestamp must never classify as a double tap")
        // Sub-minInterval duplicate edge (< 40 ms) from multi-source monitors = single.
        check(OPDLockFieldGesture.classify(lastTapAt: 10.0, now: 10.015, lastPoint: p0, point: p0) == .singleTap,
              "duplicate touch edge within 40 ms must not classify as a double tap")
        // Boundary right at 40 ms (0.0 -> 0.04 avoids binary float drift of 10.04 - 10.0) succeeds.
        check(OPDLockFieldGesture.classify(lastTapAt: 0.0, now: 0.04, lastPoint: p0, point: p0) == .doubleTap,
              "two distinct taps exactly 40 ms apart classify as a double tap")
        check(OPDLockFieldGesture.classify(lastTapAt: 10.0, now: 10.05, lastPoint: p0, point: p0) == .doubleTap,
              "two distinct taps 50 ms apart classify as a double tap")
    }

    private static func testAsciiHidMap() {
        // Every printable US-ASCII scalar (0x20...0x7E) must map to a valid HID usage
        // so vault passwords with letters, digits, or symbols never fall back to CGEvent.
        for code in UInt32(0x20)...UInt32(0x7E) {
            let scalar = Unicode.Scalar(code)!
            let mapped = OPDLockAsciiHidMap.hidUsage(for: scalar)
            check(mapped != nil, "printable ASCII '\(scalar)' (0x\(String(code, radix: 16))) must have an HID mapping")
        }
        // Spot-check shifted and unshifted password characters.
        func checkHid(_ scalar: Unicode.Scalar, _ mods: UInt8, _ usage: UInt8, _ msg: String, capsLockOn: Bool = false) {
            if let mapped = OPDLockAsciiHidMap.hidUsage(for: scalar, capsLockOn: capsLockOn) {
                check(mapped.mods == mods && mapped.usage == usage, msg)
            } else {
                check(false, msg)
            }
        }
        checkHid("s", 0, 0x16, "lowercase s")
        checkHid("S", OPDLockAsciiHidMap.shiftMod, 0x16, "uppercase S")
        checkHid("s", OPDLockAsciiHidMap.shiftMod, 0x16, "lowercase s under Caps Lock must add Shift", capsLockOn: true)
        checkHid("S", 0, 0x16, "uppercase S under Caps Lock must clear Shift", capsLockOn: true)
        checkHid("0", 0, 0x27, "digit 0")
        checkHid("0", 0, 0x27, "digit 0 is unaffected by Caps Lock", capsLockOn: true)
        checkHid("@", OPDLockAsciiHidMap.shiftMod, 0x1F, "symbol @")
        checkHid("@", OPDLockAsciiHidMap.shiftMod, 0x1F, "symbol @ keeps Shift under Caps Lock", capsLockOn: true)
        checkHid("!", OPDLockAsciiHidMap.shiftMod, 0x1E, "symbol !")
        checkHid("_", OPDLockAsciiHidMap.shiftMod, 0x2D, "symbol _")
        check(OPDLockAsciiHidMap.hidUsage(for: "中") == nil, "non-ASCII returns nil")
        check(OPDLockAsciiHidMap.hidUsage(for: "中", capsLockOn: true) == nil, "non-ASCII returns nil under Caps Lock")
    }

    private static func testLockDesktopGridSuppression() {
        // Every native lock-space surface — including `.collapsed` while a
        // dismiss animation is still playing — must keep the desktop keyView
        // hidden so white keycaps never flash behind the shrinking popover.
        check(OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(nativeLockSpaceActive: true, surface: .pin),
              "desktop key grid must stay hidden while lock PIN popover is shown")
        check(OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(nativeLockSpaceActive: true, surface: .qwerty),
              "desktop key grid must stay hidden while lock QWERTY popover is shown")
        check(OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(nativeLockSpaceActive: true, surface: .collapsed),
              "desktop key grid must stay hidden while lock popover is collapsing/dismissing")
        check(!OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(nativeLockSpaceActive: false, surface: .collapsed),
              "desktop mode must allow desktop key grid visibility")
    }

    private static func testNativeLockPopoverPrefsPolicy() {
        // Default Aqua prefs show the toggle and allow double-tap summoning.
        check(OPDNativeLockPopoverPrefsPolicy.shouldShowLockToggle(
            showTogglePref: true, hideOnExternalKeyboard: true,
            externalKeyboardConnected: false, isLoginWindowSession: false),
              "default prefs without external keyboard show the lock toggle")
        check(OPDNativeLockPopoverPrefsPolicy.shouldSummonOnFieldDoubleTap(
            doubleTapPref: true, hideOnExternalKeyboard: true,
            externalKeyboardConnected: false),
              "default prefs without external keyboard allow double-tap summoning")

        // Turning off the toggle pref hides it in Aqua, but root LoginWindow
        // always keeps its sole entry point.
        check(!OPDNativeLockPopoverPrefsPolicy.shouldShowLockToggle(
            showTogglePref: false, hideOnExternalKeyboard: false,
            externalKeyboardConnected: false, isLoginWindowSession: false),
              "disabling toggle pref hides the edge capsule in Aqua")
        check(OPDNativeLockPopoverPrefsPolicy.shouldShowLockToggle(
            showTogglePref: false, hideOnExternalKeyboard: true,
            externalKeyboardConnected: true, isLoginWindowSession: true),
              "root login-window session always keeps the toggle capsule")

        // External hardware keyboard auto-hide suppresses both triggers when opted in.
        check(!OPDNativeLockPopoverPrefsPolicy.shouldShowLockToggle(
            showTogglePref: true, hideOnExternalKeyboard: true,
            externalKeyboardConnected: true, isLoginWindowSession: false),
              "external keyboard hides the lock toggle when auto-hide is enabled")
        check(!OPDNativeLockPopoverPrefsPolicy.shouldSummonOnFieldDoubleTap(
            doubleTapPref: true, hideOnExternalKeyboard: true,
            externalKeyboardConnected: true),
              "external keyboard suppresses double-tap summon when auto-hide is enabled")
        check(OPDNativeLockPopoverPrefsPolicy.shouldShowLockToggle(
            showTogglePref: true, hideOnExternalKeyboard: false,
            externalKeyboardConnected: true, isLoginWindowSession: false),
              "disabling external-keyboard auto-hide keeps the toggle visible")
        check(!OPDNativeLockPopoverPrefsPolicy.shouldSummonOnFieldDoubleTap(
            doubleTapPref: false, hideOnExternalKeyboard: false,
            externalKeyboardConnected: false),
              "disabling double-tap pref blocks field double-tap summoning")
    }

    private static func testRootLoginWindowDisablesPin() {
        // Cold-boot root LoginWindow sessions disable PIN/pattern completely
        // and allow only the full QWERTY popover for the full macOS password.
        check(!OPDNativeLockPopoverPrefsPolicy.allowsPinUnlock(isLoginWindowSession: true),
              "root login-window session must disable PIN unlock")
        check(OPDNativeLockPopoverPrefsPolicy.allowsPinUnlock(isLoginWindowSession: false),
              "post-login Aqua user session keeps PIN unlock enabled")

        check(OPDLockUnlockSurfaceState.resolved(.pin, isLoginWindowSession: true) == .qwerty,
              "any .pin surface request in root login-window must resolve to .qwerty")
        check(OPDLockUnlockSurfaceState.resolved(.qwerty, isLoginWindowSession: true) == .qwerty,
              ".qwerty stays .qwerty in root login-window")
        check(OPDLockUnlockSurfaceState.resolved(.collapsed, isLoginWindowSession: true) == .collapsed,
              ".collapsed stays .collapsed in root login-window")
        check(OPDLockUnlockSurfaceState.resolved(.pin, isLoginWindowSession: false) == .pin,
              ".pin remains .pin in Aqua user sessions")

        check(OPDLockUnlockSurfaceState.summonedByFieldGesture(.doubleTap, isLoginWindowSession: true) == .qwerty,
              "double-tap on the cold-boot LoginWindow password field summons full QWERTY")
        check(OPDLockUnlockSurfaceState.summonedByFieldGesture(.doubleTap, isLoginWindowSession: false) == .pin,
              "double-tap on the Aqua lock password field summons PIN")
        check(OPDLockUnlockSurfaceState.summonedByFieldGesture(.singleTap, isLoginWindowSession: true) == nil,
              "single tap on the LoginWindow password field summons nothing")
    }

    private static func testUserLockKeyboardStyleAndPinOptOut() {
        // User opt-out disables PIN on Aqua native lock screen without affecting
        // cold-boot root enforcement.
        check(OPDNativeLockPopoverPrefsPolicy.allowsPinUnlock(
            isLoginWindowSession: false, userPinEnabled: true),
              "Aqua session with user PIN enabled allows PIN")
        check(!OPDNativeLockPopoverPrefsPolicy.allowsPinUnlock(
            isLoginWindowSession: false, userPinEnabled: false),
              "Aqua session with user PIN opt-out disables PIN")
        check(!OPDNativeLockPopoverPrefsPolicy.allowsPinUnlock(
            isLoginWindowSession: true, userPinEnabled: true),
              "root LoginWindow still disables PIN even if userPinEnabled is true")

        check(OPDLockUnlockSurfaceState.resolved(.pin, pinAllowed: false) == .qwerty,
              "opting out of PIN resolves .pin requests to .qwerty")
        check(OPDLockUnlockSurfaceState.summonedByFieldGesture(.doubleTap, pinAllowed: false) == .qwerty,
              "double-tap on password field summons .qwerty when PIN is disabled")
        check(OPDLockUnlockSurfaceState.summonedByFieldGesture(.doubleTap, pinAllowed: true) == .pin,
              "double-tap on password field summons .pin when PIN is allowed")

        // Style classification & root session isolation
        check(!OPDLockScreenKeyboardStyle.liquidPopover.usesClassicKeyGrid,
              "liquidPopover renders in SwiftUI stage, not classic key grid")
        check(OPDLockScreenKeyboardStyle.split.usesClassicKeyGrid
              && OPDLockScreenKeyboardStyle.split.classicLockMode == .split,
              "split style maps to classic .split lock keyboard")
        check(OPDLockScreenKeyboardStyle.floating.usesClassicKeyGrid
              && OPDLockScreenKeyboardStyle.floating.classicLockMode == .floating,
              "floating style maps to classic .floating lock keyboard")
        check(OPDNativeLockPopoverPrefsPolicy.effectiveKeyboardStyle(
            configured: .split, isLoginWindowSession: false) == .split,
              "Aqua session respects user-configured split lock keyboard")
        check(OPDNativeLockPopoverPrefsPolicy.effectiveKeyboardStyle(
            configured: .split, isLoginWindowSession: true) == .liquidPopover,
              "root LoginWindow keeps compact liquid popover regardless of user pref")

        // Classic split/floating styles reveal OPDMultiTouchKeyView ONLY on .qwerty;
        // .pin and .collapsed (dismiss transition) keep the desktop grid hidden.
        check(!OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(
            nativeLockSpaceActive: true, surface: .qwerty, keyboardStyle: .split),
              "split style reveals classic key grid on .qwerty")
        check(!OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(
            nativeLockSpaceActive: true, surface: .qwerty, keyboardStyle: .floating),
              "floating style reveals classic key grid on .qwerty")
        check(OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(
            nativeLockSpaceActive: true, surface: .pin, keyboardStyle: .split),
              "PIN surface still hides classic key grid even when QWERTY style is split")
        check(OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(
            nativeLockSpaceActive: true, surface: .collapsed, keyboardStyle: .split),
              "collapsed state keeps key grid hidden for liquid-popover dismiss safety")
        check(OPDLockUnlockSurfaceState.hidesDesktopKeyGrid(
            nativeLockSpaceActive: true, surface: .qwerty, keyboardStyle: .liquidPopover),
              "liquidPopover keeps classic key grid hidden on .qwerty")
    }

    private static func testVerifyOutcomeAndUnlockStatePolicies() {
        // 1) Verify-reply outcome: ok:true without password must NEVER enter
        //    an unlocking pulse (returns lock_host_inactive instead).
        let okWithPass = OPDLockVerifyErrorRouting.outcome(reply: ["ok": true, "password": "secret"])
        check(okWithPass == OPDLockVerifyOutcome(ok: true, errorCode: nil, passwordToInject: "secret"),
              "ok:true with non-empty password succeeds and returns password")

        let okNoPass = OPDLockVerifyErrorRouting.outcome(reply: ["ok": true, "username": "macos"])
        check(okNoPass == OPDLockVerifyOutcome(ok: false, errorCode: "lock_host_inactive", passwordToInject: nil),
              "ok:true with withheld password maps to lock_host_inactive")

        let okEmptyPass = OPDLockVerifyErrorRouting.outcome(reply: ["ok": true, "password": ""])
        check(okEmptyPass == OPDLockVerifyOutcome(ok: false, errorCode: "lock_host_inactive", passwordToInject: nil),
              "ok:true with empty password maps to lock_host_inactive")

        let nilReply = OPDLockVerifyErrorRouting.outcome(reply: nil)
        check(nilReply == OPDLockVerifyOutcome(ok: false, errorCode: "daemon_unreachable", passwordToInject: nil),
              "nil daemon reply maps to daemon_unreachable")

        let wrongSecret = OPDLockVerifyErrorRouting.outcome(reply: ["ok": false, "error": "wrong_secret"])
        check(wrongSecret == OPDLockVerifyOutcome(ok: false, errorCode: "wrong_secret", passwordToInject: nil),
              "explicit daemon error preserves error code")

        // 2) Unlock panel mode reconciliation (never falls into bogus .pattern)
        check(OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: .pin, pinEnabled: false, patternEnabled: false, defaultMode: "pin", forceNative: false) == .password,
              "no PIN and no pattern resolves to .password, never .pattern")
        check(OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: .pin, pinEnabled: true, patternEnabled: true, defaultMode: "pin", forceNative: true) == .password,
              "forceNativePassword resolves to .password")
        check(OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: .pattern, pinEnabled: true, patternEnabled: false, defaultMode: "pin", forceNative: false) == .pin,
              "mid-lock recovery from stale .pattern switches to .pin when only PIN is enabled")
        check(OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: .pattern, pinEnabled: true, patternEnabled: true, defaultMode: "pin", forceNative: false) == .pattern,
              "valid active .pattern is preserved when pattern remains enabled")

        let noVault = OPDLockUnlockStatus.parse(["ok": true, "pinEnabled": false, "patternEnabled": false])
        check(OPDLockUnlockPanelStatePolicy.shouldAutoSwitchToQwerty(status: noVault),
              "empty vault status triggers automatic switch to QWERTY")
        let forced = OPDLockUnlockStatus.parse(["ok": true, "pinEnabled": true, "forceNativePassword": true])
        check(OPDLockUnlockPanelStatePolicy.shouldAutoSwitchToQwerty(status: forced),
              "forceNativePassword status triggers automatic switch to QWERTY")
        let readyPin = OPDLockUnlockStatus.parse(["ok": true, "pinEnabled": true, "patternEnabled": false])
        check(!OPDLockUnlockPanelStatePolicy.shouldAutoSwitchToQwerty(status: readyPin),
              "healthy PIN vault stays on PIN surface")

        // 3) Sleep-aware deadline cooldown math
        check(OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: nil, now: 1000.0) == 0,
              "nil deadline yields 0 remaining seconds")
        check(OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: 1060.0, now: 1000.0) == 60,
              "exact 60s remaining yields 60")
        check(OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: 1060.0, now: 1059.1) == 1,
              "fractional second rounds up cleanly to 1")
        check(OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: 1060.0, now: 1300.0) == 0,
              "waking from 5-minute sleep past deadline immediately clears cooldown to 0")

        // 4) forcingNativePassword() preserves metadata and escalates forceNativePassword
        let escalated = readyPin.forcingNativePassword()
        check(escalated.forceNativePassword && !escalated.vaultCorrupt,
              "forcingNativePassword default sets forceNativePassword=true without marking vaultCorrupt")
        check(escalated.pinEnabled == readyPin.pinEnabled && escalated.username == readyPin.username,
              "forcingNativePassword preserves existing status fields")
        check(OPDLockUnlockPanelStatePolicy.shouldAutoSwitchToQwerty(status: escalated),
              "escalated status immediately switches future/current checks to QWERTY")
        let escalatedCorrupt = readyPin.forcingNativePassword(vaultCorrupt: true)
        check(escalatedCorrupt.forceNativePassword && escalatedCorrupt.vaultCorrupt,
              "forcingNativePassword(vaultCorrupt: true) marks vaultCorrupt so repeat lock can self-heal")

        // 4b) Pending delayed switch preserves .pattern / .pin during the 420 ms error banner shake
        check(OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: .pattern, pinEnabled: false, patternEnabled: true, defaultMode: "pattern",
            forceNative: true, hasPendingDelayedSwitch: true) == .pattern,
              "pattern mode must stay .pattern during 420 ms error banner beat (never flash to PIN)")
        check(OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: .pin, pinEnabled: true, patternEnabled: false, defaultMode: "pin",
            forceNative: true, hasPendingDelayedSwitch: true) == .pin,
              "PIN mode stays .pin during 420 ms error banner beat")
        check(OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: .pattern, pinEnabled: false, patternEnabled: true, defaultMode: "pattern",
            forceNative: true, hasPendingDelayedSwitch: false) == .password,
              "without pending delayed switch, forceNative resolves .pattern to .password")

        // 5) Lockout overwrite & hidden-status auto-switch guards
        check(!OPDLockUnlockPanelStatePolicy.replyCarriesLockoutFields(nil),
              "nil daemon reply carries no lockout fields")
        check(!OPDLockUnlockPanelStatePolicy.replyCarriesLockoutFields(["ok": false, "error": "lock_host_inactive"]),
              "session error without lockout keys must not overwrite existing model lockout state")
        check(OPDLockUnlockPanelStatePolicy.replyCarriesLockoutFields(["ok": false, "failCount": 3]),
              "verify failure with failCount updates model lockout state")
        check(OPDLockUnlockPanelStatePolicy.replyCarriesLockoutFields(["ok": false, "cooldownRemaining": 30]),
              "verify failure with cooldownRemaining updates model lockout state")

        check(!OPDLockUnlockPanelStatePolicy.shouldAutoSwitchOnStatusChange(
            reconciled: .password, isPresented: false, hasPendingDelayedSwitch: false),
              "collapsed/hidden stage must NEVER auto-summon QWERTY on statusSyncKey change")
        check(!OPDLockUnlockPanelStatePolicy.shouldAutoSwitchOnStatusChange(
            reconciled: .password, isPresented: true, hasPendingDelayedSwitch: true),
              "active error-banner delayed switch must not be cut short by statusSyncKey change")
        check(OPDLockUnlockPanelStatePolicy.shouldAutoSwitchOnStatusChange(
            reconciled: .password, isPresented: true, hasPendingDelayedSwitch: false),
              "presented stage switches to QWERTY when status transitions to password-only")
        check(!OPDLockUnlockPanelStatePolicy.shouldAutoSwitchOnStatusChange(
            reconciled: .pin, isPresented: true, hasPendingDelayedSwitch: false),
              "presented PIN mode stays on PIN")
    }

    private static func testPasswordInjectionGuardAndHidQueue() {
        // 1) Live lock-screen password injection guard (P0 unlock-race protection)
        check(OPDLockPasswordInjectionPolicy.shouldContinueInjection(
            nativeLockSpaceActive: true,
            isLoginWindowSession: false,
            sessionSnapshot: .valid(onConsole: true, screenIsLocked: true),
            secureInputEnabled: true),
              "active on-console locked Aqua session with Secure Event Input allows injection")
        check(!OPDLockPasswordInjectionPolicy.shouldContinueInjection(
            nativeLockSpaceActive: true,
            isLoginWindowSession: false,
            sessionSnapshot: .valid(onConsole: true, screenIsLocked: false),
            secureInputEnabled: true),
              "unlocked session MUST abort injection even if cached nativeLockSpaceActive is still true")
        check(!OPDLockPasswordInjectionPolicy.shouldContinueInjection(
            nativeLockSpaceActive: true,
            isLoginWindowSession: false,
            sessionSnapshot: .valid(onConsole: false, screenIsLocked: true),
            secureInputEnabled: true),
              "off-console background user session MUST abort injection")
        check(!OPDLockPasswordInjectionPolicy.shouldContinueInjection(
            nativeLockSpaceActive: true,
            isLoginWindowSession: false,
            sessionSnapshot: .unknown,
            secureInputEnabled: true),
              "unknown CGSession snapshot MUST fail closed and abort injection")
        check(!OPDLockPasswordInjectionPolicy.shouldContinueInjection(
            nativeLockSpaceActive: true,
            isLoginWindowSession: false,
            sessionSnapshot: .valid(onConsole: true, screenIsLocked: true),
            secureInputEnabled: false),
              "missing Secure Event Input MUST abort injection")
        check(!OPDLockPasswordInjectionPolicy.shouldContinueInjection(
            nativeLockSpaceActive: true,
            isLoginWindowSession: true,
            sessionSnapshot: .valid(onConsole: true, screenIsLocked: true),
            secureInputEnabled: true),
              "root LoginWindow session MUST never run Aqua vault password injection")
        check(!OPDLockPasswordInjectionPolicy.shouldContinueInjection(
            nativeLockSpaceActive: false,
            isLoginWindowSession: false,
            sessionSnapshot: .valid(onConsole: true, screenIsLocked: true),
            secureInputEnabled: true),
              "inactive lock space MUST abort injection")

        // 2) Generation-guarded serialized FIFO HID pulse queue (preserves repeated keys
        //    and prevents a cancelled Task A waking late from clobbering a newer Task B)
        var q = OPDLockHidPulseQueue()
        check(q.isEmpty && q.count == 0 && !q.isDraining, "fresh HID queue is empty and idle")
        let p1 = OPDLockHidPulse(mods: 0, usage: 0x1E)
        let p2 = OPDLockHidPulse(mods: 0, usage: 0x1E) // repeated digit "1"
        let p3 = OPDLockHidPulse(mods: OPDLockAsciiHidMap.shiftMod, usage: 0x04) // "A"
        let genA = q.enqueue([p1, p2])
        check(genA != nil && q.isDraining, "first enqueue starts a single consumer drain generation")
        let genDup = q.enqueue([p3])
        check(genDup == nil, "enqueue while draining must NOT spawn a second consumer")
        check(q.count == 3, "enqueue preserves repeated pulses")
        check(q.dequeueNext(for: genA!) == p1, "FIFO dequeue returns first pulse")
        check(q.dequeueNext(for: genA!) == p2, "FIFO dequeue returns repeated second pulse without dropping")

        // Simulate cancel + immediate re-enqueue before cancelled Task A resumes on @MainActor
        let wasDraining = q.cancelAll()
        check(wasDraining && q.isEmpty && !q.isDraining, "cancelAll flushes queue and clears active drain")
        check(!q.ownsDrain(genA!), "cancelled Task A immediately loses drain ownership (no stale clearAllKeys)")
        let genB = q.enqueue([p3])
        check(genB != nil && genB != genA && q.ownsDrain(genB!), "re-enqueue after cancel allocates a distinct generation")
        // Late-waking Task A tries to dequeue and run its defer finishDrain: must be complete no-ops
        check(q.dequeueNext(for: genA!) == nil, "stale Task A cannot steal Task B's queued pulse")
        q.finishDrain(genA!)
        check(q.isDraining && q.ownsDrain(genB!), "stale Task A defer finishDrain must NOT clear Task B's drain handle")
        check(q.dequeueNext(for: genB!) == p3, "Task B still owns and consumes its pulse cleanly")
        q.finishDrain(genB!)
        check(!q.isDraining, "Task B cleanly finishes drain when done")

        // 3) In-flight verify reply delivery guard (prevents zombie QWERTY popup on dismiss
        //    and prevents clobbering manual QWERTY typing when user switched mid-verify)
        check(OPDLockVerifyReplyPolicy.disposition(
            taskCancelled: false, nativeLockSpaceActive: true, cycleMatches: true,
            verifyMatches: true, isVisible: true, activeSurface: .pin) == .deliver,
              "active matching verify on visible .pin surface delivers")
        check(OPDLockVerifyReplyPolicy.disposition(
            taskCancelled: false, nativeLockSpaceActive: true, cycleMatches: true,
            verifyMatches: true, isVisible: false, activeSurface: .collapsed) == .drop,
              "dismissed popover MUST drop late verify reply (no 420 ms zombie QWERTY popup)")
        check(OPDLockVerifyReplyPolicy.disposition(
            taskCancelled: false, nativeLockSpaceActive: true, cycleMatches: true,
            verifyMatches: true, isVisible: true, activeSurface: .qwerty) == .drop,
              "switching to manual .qwerty mid-verify MUST drop late verify reply")
        check(OPDLockVerifyReplyPolicy.disposition(
            taskCancelled: false, nativeLockSpaceActive: true, cycleMatches: true,
            verifyMatches: false, isVisible: true, activeSurface: .pin) == .drop,
              "superseded verify generation MUST drop")
        check(OPDLockVerifyReplyPolicy.disposition(
            taskCancelled: false, nativeLockSpaceActive: true, cycleMatches: false,
            verifyMatches: true, isVisible: true, activeSurface: .pin) == .drop,
              "cross-lock-cycle reply MUST drop")
        check(OPDLockVerifyReplyPolicy.disposition(
            taskCancelled: true, nativeLockSpaceActive: true, cycleMatches: true,
            verifyMatches: true, isVisible: true, activeSurface: .pin) == .drop,
              "cancelled verify task MUST drop")

        // 4) Classic split/floating <-> PIN transition audio, Caps Lock refresh & stage symmetry
        let toClassicSoundOn = OPDLockClassicTransitionPolicy.actions(
            fromClassic: false, toClassic: true, keySoundEnabled: true)
        check(toClassicSoundOn == OPDLockClassicTransitionActions(
            suspendClassicAudio: false, resumeClassicAudio: true, refreshCapsLock: true, stagePresented: false),
              "PIN -> classic resumes classic audio (when enabled), refreshes Caps Lock, and marks Liquid stage not presented")
        let toClassicSoundOff = OPDLockClassicTransitionPolicy.actions(
            fromClassic: false, toClassic: true, keySoundEnabled: false)
        check(!toClassicSoundOff.resumeClassicAudio && toClassicSoundOff.refreshCapsLock && !toClassicSoundOff.stagePresented,
              "PIN -> classic respects disabled key sound while still refreshing Caps Lock and marking stage not presented")
        let backToPin = OPDLockClassicTransitionPolicy.actions(
            fromClassic: true, toClassic: false, keySoundEnabled: true)
        check(backToPin == OPDLockClassicTransitionActions(
            suspendClassicAudio: true, resumeClassicAudio: false, refreshCapsLock: false, stagePresented: true),
              "classic -> PIN MUST suspend AVAudioEngine and restore stagePresented=true")
        let liquidOnly = OPDLockClassicTransitionPolicy.actions(
            fromClassic: false, toClassic: false, keySoundEnabled: true)
        check(liquidOnly == OPDLockClassicTransitionActions(
            suspendClassicAudio: false, resumeClassicAudio: false, refreshCapsLock: false, stagePresented: true),
              "liquid PIN <-> QWERTY leaves classic audio untouched and keeps stage presented")
        check(OPDLockClassicTransitionPolicy.shouldRefreshCapsLockOnShow(showClassic: true),
              "direct classic split/floating lock show MUST refresh hardware Caps Lock")
        check(!OPDLockClassicTransitionPolicy.shouldRefreshCapsLockOnShow(showClassic: false),
              "liquid popover show does not need classic keyView Caps Lock refresh")

        // 5) Caps Lock probe source policy (P0: never call CGEventSource.flagsState on
        //    root LoginWindow or under Secure Event Input)
        check(OPDLockCapsLockProbePolicy.preferredSource(
            isLoginWindowSession: true, secureInputEnabled: false) == .iohidModifierLockState,
              "root LoginWindow MUST read IOHID modifier lock state to avoid SkyLight deadlock")
        check(OPDLockCapsLockProbePolicy.preferredSource(
            isLoginWindowSession: true, secureInputEnabled: true) == .iohidModifierLockState,
              "root LoginWindow with Secure Input MUST read IOHID modifier lock state")
        check(OPDLockCapsLockProbePolicy.preferredSource(
            isLoginWindowSession: false, secureInputEnabled: true) == .iohidModifierLockState,
              "Aqua lock screen under Secure Input MUST read IOHID modifier lock state")
        check(OPDLockCapsLockProbePolicy.preferredSource(
            isLoginWindowSession: false, secureInputEnabled: false) == .cgEventSourceFlags,
              "ordinary unlocked desktop may read CGEventSource flags")

        // 6) Dropped verify side-effect propagation (dismiss/switch mid-verify must still
        //    sync lockoutGeneration and escalate forceNativePassword / vaultCorrupt, while
        //    a stale request superseded by a newer verify or healthy recovery applies zero effects)
        let droppedLockout = OPDLockVerifyReplyPolicy.droppedVerifyEffects(
            outcomeOk: false, errorCode: "wrong_secret", forceNativeFlag: false,
            hasLockoutFields: true, nativeLockSpaceActive: true, cycleMatches: true,
            isLatestSubmittedVerify: true)
        check(droppedLockout == OPDLockDroppedVerifyEffects(
            bumpLockoutGeneration: true, escalateForceNative: false, markVaultCorrupt: false),
              "dropped wrong_secret with lockout fields MUST bump lockoutGeneration")

        let droppedForce = OPDLockVerifyReplyPolicy.droppedVerifyEffects(
            outcomeOk: false, errorCode: "wrong_secret", forceNativeFlag: true,
            hasLockoutFields: true, nativeLockSpaceActive: true, cycleMatches: true,
            isLatestSubmittedVerify: true)
        check(droppedForce == OPDLockDroppedVerifyEffects(
            bumpLockoutGeneration: true, escalateForceNative: true, markVaultCorrupt: false),
              "dropped terminal attempt MUST both bump lockoutGeneration and escalate forceNative")

        let droppedDaemonDown = OPDLockVerifyReplyPolicy.droppedVerifyEffects(
            outcomeOk: false, errorCode: "daemon_unreachable", forceNativeFlag: false,
            hasLockoutFields: false, nativeLockSpaceActive: true, cycleMatches: true,
            isLatestSubmittedVerify: true)
        check(droppedDaemonDown == OPDLockDroppedVerifyEffects(
            bumpLockoutGeneration: false, escalateForceNative: true, markVaultCorrupt: true),
              "dropped daemon_unreachable MUST escalate forceNative and mark vaultCorrupt for recovery")

        let droppedCrossCycle = OPDLockVerifyReplyPolicy.droppedVerifyEffects(
            outcomeOk: false, errorCode: "daemon_unreachable", forceNativeFlag: true,
            hasLockoutFields: true, nativeLockSpaceActive: true, cycleMatches: false,
            isLatestSubmittedVerify: true)
        check(droppedCrossCycle == OPDLockDroppedVerifyEffects(
            bumpLockoutGeneration: false, escalateForceNative: false, markVaultCorrupt: false),
              "cross-cycle dropped verify MUST apply zero side effects to new lock cycle")

        let supersededDaemonDown = OPDLockVerifyReplyPolicy.droppedVerifyEffects(
            outcomeOk: false, errorCode: "daemon_unreachable", forceNativeFlag: false,
            hasLockoutFields: false, nativeLockSpaceActive: true, cycleMatches: true,
            isLatestSubmittedVerify: false)
        check(supersededDaemonDown == OPDLockDroppedVerifyEffects(
            bumpLockoutGeneration: false, escalateForceNative: false, markVaultCorrupt: false),
              "superseded older verify returning daemon_unreachable MUST NOT kick active verify to QWERTY")

        let supersededOldLockout = OPDLockVerifyReplyPolicy.droppedVerifyEffects(
            outcomeOk: false, errorCode: "wrong_secret", forceNativeFlag: true,
            hasLockoutFields: true, nativeLockSpaceActive: true, cycleMatches: true,
            isLatestSubmittedVerify: false)
        check(supersededOldLockout == OPDLockDroppedVerifyEffects(
            bumpLockoutGeneration: false, escalateForceNative: false, markVaultCorrupt: false),
              "superseded older verify returning stale failCount/cdRem MUST NOT overwrite newer lockout")

        // 7) Status-loading window input gate (never shoot raw HID PIN digits while status==nil)
        check(!OPDLockStatusLoadingPolicy.allowsRawHidPinInput(hasUnlockStatus: false),
              "status==nil loading window MUST NOT emit raw HID PIN digits into macOS password field")
        check(!OPDLockStatusLoadingPolicy.isPinPadInteractive(hasUnlockStatus: false),
              "PIN pad stays non-interactive while status query is in flight")
        check(OPDLockStatusLoadingPolicy.isPinPadInteractive(hasUnlockStatus: true),
              "PIN pad becomes interactive once unlock status lands")

        // 8) Cross-morphology / cross-frame dismiss interruption guard (never reuse stale
        //    presentation transform across classic split/floating <-> liquid droplet or resize)
        check(OPDLockPopoverInterruptPolicy.shouldReusePresentationTransform(
            wasWindowVisible: true, frameChanged: false, wasClassic: false, targetClassic: false),
              "same liquid stage interrupted mid-dismiss at same frame may reverse smoothly")
        check(OPDLockPopoverInterruptPolicy.shouldReusePresentationTransform(
            wasWindowVisible: true, frameChanged: false, wasClassic: true, targetClassic: true),
              "same classic keyboard interrupted mid-dismiss at same frame may reverse smoothly")
        check(!OPDLockPopoverInterruptPolicy.shouldReusePresentationTransform(
            wasWindowVisible: true, frameChanged: true, wasClassic: true, targetClassic: false),
              "classic dismiss interrupted by liquid PIN MUST NOT reuse classic slide transform")
        check(!OPDLockPopoverInterruptPolicy.shouldReusePresentationTransform(
            wasWindowVisible: true, frameChanged: true, wasClassic: false, targetClassic: true),
              "liquid dismiss interrupted by classic split MUST NOT reuse 0.56x0.34 droplet transform")
        check(!OPDLockPopoverInterruptPolicy.shouldReusePresentationTransform(
            wasWindowVisible: true, frameChanged: false, wasClassic: true, targetClassic: false),
              "morphology switch MUST NOT reuse presentation transform even if frames match")
        check(!OPDLockPopoverInterruptPolicy.shouldReusePresentationTransform(
            wasWindowVisible: true, frameChanged: true, wasClassic: false, targetClassic: false),
              "resized liquid panel (e.g. rotation mid-dismiss) MUST NOT reuse old-frame transform")
        check(!OPDLockPopoverInterruptPolicy.shouldReusePresentationTransform(
            wasWindowVisible: false, frameChanged: false, wasClassic: false, targetClassic: false),
              "hidden panel never reuses a presentation transform")

        // 9) Monotonic Shift double-tap guard (rejects clock step-back & stale gaps)
        check(!OPDLockShiftDoubleTapPolicy.isDoubleTap(previousTimestamp: nil, now: 0.1),
              "first tap with no previous timestamp is never a double-tap")
        check(OPDLockShiftDoubleTapPolicy.isDoubleTap(previousTimestamp: 100.0, now: 100.20),
              "200ms monotonic second tap promotes Shift to Caps Lock")
        check(!OPDLockShiftDoubleTapPolicy.isDoubleTap(previousTimestamp: 100.0, now: 100.40),
              "400ms gap does not trigger Caps Lock")
        check(!OPDLockShiftDoubleTapPolicy.isDoubleTap(previousTimestamp: 100.0, now: 99.5),
              "negative delta (clock step-back) MUST NOT false-trigger Caps Lock")

        // 10) Scoped unlock-settings transient editor clear policy
        check(OPDUnlockSettingsEditorClearPolicy.shouldClearTransientEditor(closingWindowMatchesMain: true),
              "closing the owning main settings window clears plaintext password/PIN editor")
        check(!OPDUnlockSettingsEditorClearPolicy.shouldClearTransientEditor(closingWindowMatchesMain: false),
              "closing unrelated windows (Face Enroll, export sheet, alerts) MUST NOT wipe editor")

        // 11) PIN entry & banner state machine (retry dot visibility, mid-verify/mid-entry
        //     dismiss reset, and healthy mid-lock daemon recovery)
        var retrySt = OPDLockUnlockEntryState(enteredPin: "", bannerMessage: "密码错误，剩 4 次")
        let sub1 = retrySt.appendDigit("1", maxLength: 6, autoSubmitLength: 6, entryLocked: false)
        check(!sub1 && retrySt.enteredPin == "1" && retrySt.bannerMessage.isEmpty,
              "typing a retry digit after wrong PIN MUST clear bannerMessage so PIN dots reappear")

        var timeoutSt = OPDLockUnlockEntryState(enteredPin: "", bannerMessage: "解锁未生效，请重试")
        timeoutSt.deleteLast(entryLocked: false)
        check(timeoutSt.enteredPin.isEmpty && timeoutSt.bannerMessage.isEmpty,
              "pressing delete on empty entry with stale banner clears bannerMessage")

        var lockedSt = OPDLockUnlockEntryState(enteredPin: "12", bannerMessage: "请 30 秒后重试")
        let subLocked = lockedSt.appendDigit("3", maxLength: 6, autoSubmitLength: 6, entryLocked: true)
        lockedSt.deleteLast(entryLocked: true)
        check(!subLocked && lockedSt.enteredPin == "12" && lockedSt.bannerMessage == "请 30 秒后重试",
              "locked/cooldown entry ignores digits and delete without clearing cooldown banner")

        var midVerifySt = OPDLockUnlockEntryState(enteredPin: "123456", bannerMessage: "")
        midVerifySt.clearForDismiss(hasActiveCooldown: false)
        check(midVerifySt.enteredPin.isEmpty && midVerifySt.bannerMessage.isEmpty,
              "dismissing mid-verify MUST wipe full-length enteredPin so reopen never wedges keypad")
        let subAfterReopen = midVerifySt.appendDigit("9", maxLength: 6, autoSubmitLength: 6, entryLocked: false)
        check(!subAfterReopen && midVerifySt.enteredPin == "9",
              "reopened keypad accepts fresh digits starting from index 0")

        var midEntrySt = OPDLockUnlockEntryState(enteredPin: "123", bannerMessage: "剩余 4 次机会")
        midEntrySt.clearForDismiss(hasActiveCooldown: false)
        check(midEntrySt.enteredPin.isEmpty && midEntrySt.bannerMessage.isEmpty,
              "dismissing mid-entry MUST wipe partial prefix so next attempt never concatenates old digits")

        var cdDismissSt = OPDLockUnlockEntryState(enteredPin: "12", bannerMessage: "请 28 秒后重试")
        cdDismissSt.clearForDismiss(hasActiveCooldown: true)
        check(cdDismissSt.enteredPin.isEmpty && cdDismissSt.bannerMessage == "请 28 秒后重试",
              "dismissing during active cooldown wipes enteredPin while preserving cooldown banner")

        var recoverSt = OPDLockUnlockEntryState(enteredPin: "", bannerMessage: "已切换至系统密码")
        recoverSt.reconcileForStatusSync(
            forceNative: false, hasActiveCooldown: false, hasPendingDelayedSwitch: false,
            failCount: 0, triesUntilNextLock: 0)
        check(recoverSt.bannerMessage.isEmpty,
              "healthy mid-lock daemon recovery MUST clear stale fallback banner so PIN dots stay visible")

        var recoverWithFails = OPDLockUnlockEntryState(enteredPin: "", bannerMessage: "已切换至系统密码")
        recoverWithFails.reconcileForStatusSync(
            forceNative: false, hasActiveCooldown: false, hasPendingDelayedSwitch: false,
            failCount: 1, triesUntilNextLock: 4)
        check(recoverWithFails.bannerMessage == "剩余 4 次机会",
              "daemon recovery with prior failures shows remaining-tries hint instead of stale fallback banner")

        var pendingSwitchSt = OPDLockUnlockEntryState(enteredPin: "", bannerMessage: "已切换至系统密码")
        pendingSwitchSt.reconcileForStatusSync(
            forceNative: false, hasActiveCooldown: false, hasPendingDelayedSwitch: true,
            failCount: 0, triesUntilNextLock: 0)
        check(pendingSwitchSt.bannerMessage == "已切换至系统密码",
              "active 420ms delayed switch beat keeps its error banner intact")
    }
}
