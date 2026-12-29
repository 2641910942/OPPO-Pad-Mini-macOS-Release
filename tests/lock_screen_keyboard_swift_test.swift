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
        testModeMapping()
        testToggleGeometry()
        testDirectTouchSplit()
        testDirectTouchFloating()
        testHiddenTouchRects()
        testNotificationActions()
        testAttachVisibilityPolicy()
        testHostReconcile()
        testLoginWindowAutoPopupPolicy()
        testLockEntryPolicy()
        testLockRouting()
        testLoginWindowAuthDBState()
        testWakeLockPolicy()
        testPopoverMerge()

        if failures > 0 {
            fputs("FAILED: lock_screen_keyboard_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: lock_screen_keyboard_swift_test (14/14 suites: mode-mapping + toggle-geometry + split-touch + floating-touch + hidden-touch + notifications + host-reconcile + attach-visibility + loginwindow-auto-popup + lock-entry-policy + lock-routing + loginwindow-authdb-state + wake-lock-policy + popover-merge)")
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
}
