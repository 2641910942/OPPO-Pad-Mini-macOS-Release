// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit lock-screen keyboard state decisions shared by:
//   - OPDKeyboardController (native Aqua lock-screen keyboard, toggle and direct-touch rects)
//   - Host-side Gate C unit tests (tests/lock_screen_keyboard_swift_test.swift)

import CoreGraphics
import Foundation

/// Presentation modes a keyboard may take while hosted in the native Aqua lock screen.
/// The full-width docked keyboard is never offered there; any docked preference falls
/// back to split so the password field stays visible.
public enum OPDLockScreenKeyboardMode: Int, Equatable, Sendable {
    case split = 0
    case floating = 1

    /// Maps a desktop preference to the lock-screen mode.
    public static func resolved(desktopMode: Int) -> OPDLockScreenKeyboardMode {
        // OPDKeyboardPresentationMode raw values: docked = 0, floating = 1, split = 2.
        desktopMode == 1 ? .floating : .split
    }
}

/// User-selectable full-password keyboard style on the native Aqua lock screen.
/// - `liquidPopover`: centered dark Liquid Glass 4-row popover above the password box
///   (shares the 120 Hz morph stage with the PIN/pattern popover).
/// - `split`: classic two-wing split thumb keyboard (`OPDMultiTouchKeyView`) with the
///   central password channel kept unobstructed.
/// - `floating`: classic draggable floating mini keyboard (`OPDMultiTouchKeyView`).
public enum OPDLockScreenKeyboardStyle: Int, CaseIterable, Equatable, Sendable {
    case liquidPopover = 0
    case split = 1
    case floating = 2

    /// True when the full-password QWERTY surface renders through the classic AppKit
    /// `OPDMultiTouchKeyView` instead of the compact Liquid Glass SwiftUI popover.
    public var usesClassicKeyGrid: Bool {
        self != .liquidPopover
    }

    /// Corresponding classic lock-screen keyboard mode when `usesClassicKeyGrid` is true.
    public var classicLockMode: OPDLockScreenKeyboardMode? {
        switch self {
        case .liquidPopover: return nil
        case .split: return .split
        case .floating: return .floating
        }
    }
}

/// Pair of direct-touch rects published to the kernel. The kernel accepts exactly two:
/// `primary` and `secondary` (zero-sized secondary clears it).
public struct OPDDirectTouchRects: Equatable, Sendable {
    public let primary: CGRect
    public let secondary: CGRect

    public init(primary: CGRect, secondary: CGRect) {
        self.primary = primary
        self.secondary = secondary
    }
}

/// Pure geometry for the lock-screen keyboard toggle and its direct-touch region.
public enum OPDLockScreenKeyboardGeometry {
    /// Side length of the square glass toggle button.
    public static let toggleSide: CGFloat = 48
    /// Distance between the toggle and the screen edge / keyboard top.
    public static let toggleMargin: CGFloat = 8

    /// Frame of the toggle button: bottom-left of the screen, stacked just above the
    /// split keyboard band so it never overlaps a wing or the central password channel.
    public static func toggleRect(in screenFrame: CGRect) -> CGRect {
        let splitHeight = min(344, screenFrame.height * 0.40).rounded()
        let x = (screenFrame.minX + toggleMargin).rounded()
        let y = (min(screenFrame.maxY - toggleSide - toggleMargin,
                     screenFrame.minY + 4 + splitHeight + toggleMargin)).rounded()
        return CGRect(x: x, y: y, width: toggleSide, height: toggleSide)
    }

    /// Builds the two direct-touch rects published to the kernel while the keyboard is
    /// visible in the lock screen. The toggle stays tappable in both layouts and the
    /// central channel between split wings is never covered:
    /// - split: the toggle is unioned into the left wing (same left side of the channel).
    /// - floating: primary is the floating keyboard, secondary is the toggle.
    public static func directTouchRects(
        keyboardFrame: CGRect,
        mode: OPDLockScreenKeyboardMode,
        wings: (left: CGRect, right: CGRect)?,
        toggleFrame: CGRect?
    ) -> OPDDirectTouchRects {
        let toggle: CGRect? = (toggleFrame.map { $0.isEmpty } ?? true) ? nil : toggleFrame
        if mode == .split, let wings {
            var left = wings.left
            if let t = toggle { left = left.union(t) }
            return OPDDirectTouchRects(primary: left, secondary: wings.right)
        }
        return OPDDirectTouchRects(primary: keyboardFrame, secondary: toggle ?? .zero)
    }

    /// Direct-touch rects while the keyboard is hidden: only the toggle button.
    public static func hiddenDirectTouchRects(toggleFrame: CGRect?) -> OPDDirectTouchRects {
        let toggle: CGRect? = (toggleFrame.map { $0.isEmpty } ?? true) ? nil : toggleFrame
        return OPDDirectTouchRects(primary: toggle ?? .zero, secondary: .zero)
    }

    /// Folds a lock-screen popover frame into the published direct-touch rects. The
    /// popover sits above the keyboard with a 4 pt gap, so it intersects neither
    /// wing; the kernel only accepts two rects and the central password channel
    /// between split wings must never be covered. Rules:
    /// - intersects a wing: union into that wing (unchanged behaviour);
    /// - touches neither wing: join whichever wing is nearer (by horizontal centre),
    ///   so the union stays on one side of the channel;
    /// - no secondary wing (floating keyboard): join the primary rect.
    public static func mergingPopover(
        into rects: OPDDirectTouchRects,
        popoverFrame: CGRect
    ) -> OPDDirectTouchRects {
        var primary = rects.primary
        var secondary = rects.secondary
        let pf = popoverFrame
        if primary.intersects(pf) {
            primary = primary.union(pf)
        } else if secondary.intersects(pf) {
            secondary = secondary.union(pf)
        } else if secondary.isEmpty {
            primary = primary.union(pf)
        } else {
            let primaryIsNearer = abs(pf.midX - primary.midX) < abs(pf.midX - secondary.midX)
            if primaryIsNearer {
                primary = primary.union(pf)
            } else {
                secondary = secondary.union(pf)
            }
        }
        return OPDDirectTouchRects(primary: primary, secondary: secondary)
    }
}

/// Geometry for the floating lock-screen unlock surfaces (redesign): the native
/// Aqua lock screen keeps its own password field and clock; our popover cards
/// sit directly above the native password field (covering the user avatar
/// cleanly instead of colliding with its edge) and stay well below the clock.
/// All rects are in screen points, y up (AppKit coordinates).
public enum OPDLockUnlockSurfaceGeometry {
    /// Top of the native password field in AppKit y-up coordinates.
    /// Native macOS lock screen scales the bottom offset of the password pill
    /// with screen height (~12.8%):
    /// - landscape 1008×672: 672 * 0.128 = 86 pt (password box ~y 44..84)
    /// - portrait  672×1008: 1008 * 0.128 = 129 pt (password box ~y 82..120)
    /// Keeping a floor of 86 pt preserves landscape alignment while lifting
    /// portrait popovers cleanly above the taller portrait password box.
    public static func fieldTop(in screenFrame: CGRect) -> CGFloat {
        screenFrame.minY + max(86, (screenFrame.height * 0.128).rounded())
    }

    /// Bottom of the native lock-screen clock in AppKit y-up coordinates.
    /// On the 1008×672 landscape panel the clock occupies roughly the top 25%.
    public static func clockBottom(in screenFrame: CGRect) -> CGFloat {
        screenFrame.maxY - min(172, (screenFrame.height * 0.256).rounded())
    }

    /// Touch hit rect covering the native lock-screen password box (centred
    /// near the bottom of the screen) for double-tap PIN summoning. Tracks
    /// `fieldTop` across both landscape and portrait and stays strictly below
    /// `floatingBand` so it never overlaps the popover cards.
    public static func nativePasswordFieldHitRect(in screenFrame: CGRect) -> CGRect {
        let w = min(280, max(220, (screenFrame.width * 0.34).rounded()))
        let h: CGFloat = 62
        let top = fieldTop(in: screenFrame)
        let x = (screenFrame.midX - w / 2).rounded()
        let y = max(screenFrame.minY + 12, (top - h).rounded())
        return CGRect(x: x, y: y, width: w, height: h)
    }

    /// Vertical band the floating popover cards occupy: directly above the
    /// native password field and cleanly below the lock-screen clock.
    public static func floatingBand(in screenFrame: CGRect) -> CGRect {
        let fieldGap: CGFloat = 6
        let clockGap: CGFloat = 8
        let y0 = fieldTop(in: screenFrame) + fieldGap
        let y1 = clockBottom(in: screenFrame) - clockGap
        return CGRect(x: screenFrame.minX,
                      y: y0,
                      width: screenFrame.width,
                      height: max(0, y1 - y0))
    }

    /// Frame for the unified transparent Liquid Glass morphing stage window.
    /// Both the PIN card and the QWERTY card sit bottom-centred inside this
    /// fixed-size stage (`bottomBleed` pt above the stage's bottom edge) so
    /// switching PIN ↔ QWERTY morphs smoothly in place with zero window resize
    /// while the downward arrow tip stays pinned at `floatingBand.minY`.
    public static func stageFrame(
        in screenFrame: CGRect,
        stageSize: CGSize,
        bottomBleed: CGFloat = 8
    ) -> CGRect {
        let band = floatingBand(in: screenFrame)
        let w = min(stageSize.width, band.width)
        let h = min(stageSize.height, band.height + bottomBleed)
        let x = (band.midX - w / 2).rounded()
        let y = max(screenFrame.minY, (band.minY - bottomBleed).rounded())
        return CGRect(x: x, y: y, width: w, height: max(0, h))
    }

    /// Frame for the floating PIN popover: centred horizontally in the floating
    /// band, anchored to the band's bottom (floating directly above the user
    /// avatar and password field, well below the clock).
    public static func pinPadFrame(in screenFrame: CGRect, padSize: CGSize) -> CGRect {
        let band = floatingBand(in: screenFrame)
        let w = min(padSize.width, band.width)
        let h = min(padSize.height, band.height)
        let x = (band.midX - w / 2).rounded()
        let y = band.minY.rounded()
        return CGRect(x: x, y: y, width: w, height: h)
    }

    /// Frame for the floating QWERTY popover: centred horizontally, anchored
    /// just above the user avatar and password field (matching the iPadOS
    /// floating popover keyboard design).
    public static func qwertyFrame(keyboardSize: CGSize, in screenFrame: CGRect, gapAboveField: CGFloat = 6) -> CGRect {
        let band = floatingBand(in: screenFrame)
        let w = min(keyboardSize.width, band.width)
        let h = min(keyboardSize.height, band.height)
        let x = (screenFrame.midX - w / 2).rounded()
        let y = max(band.minY, fieldTop(in: screenFrame) + gapAboveField).rounded()
        return CGRect(x: x, y: y, width: w, height: max(0, h))
    }

    /// Direct-touch rects while a floating unlock surface is visible. Published
    /// as two independent rects (`primary` = floating popover, `secondary` =
    /// edge toggle capsule) so we never create a giant bounding-box union across
    /// the screen. The native password field and avatar stay 100% uncovered.
    public static func floatingDirectTouchRects(
        surfaceFrame: CGRect,
        toggleFrame: CGRect?
    ) -> OPDDirectTouchRects {
        let toggle: CGRect? = (toggleFrame.map { $0.isEmpty } ?? true) ? nil : toggleFrame
        return OPDDirectTouchRects(primary: surfaceFrame, secondary: toggle ?? .zero)
    }
}

/// Folded presentation state for the lock-screen unlock surfaces (redesign).
/// The native Aqua lock screen keeps its own password field; our surfaces layer
/// on top of it:
/// - `collapsed`: everything hidden — only the glass toggle capsule remains
///   (fixes "the lock keyboard cannot be dismissed": the toggle folds all).
/// - `pin`: the floating PIN pad is up (its 使用系统密码 pill switches to qwerty).
/// - `qwerty`: the floating QWERTY keyboard is up (its 返回 PIN pill switches back).
public enum OPDLockUnlockSurfaceState: Equatable, Sendable {
    case collapsed
    case pin
    case qwerty

    /// Stable integer for logs (kbd-status / attach lines).
    public var rawValue: Int {
        switch self {
        case .collapsed: return 0
        case .pin: return 1
        case .qwerty: return 2
        }
    }

    /// What a tap on the toggle capsule does: collapsed expands to the
    /// daemon-preferred surface; an expanded surface folds back to collapsed.
    public static func toggled(_ current: OPDLockUnlockSurfaceState, preferred: OPDLockUnlockMode) -> OPDLockUnlockSurfaceState {
        if current == .collapsed {
            return preferred == .password ? .qwerty : .pin
        }
        return .collapsed
    }

    /// What a double-tap on the native password field summons: the PIN pad when
    /// PIN unlock is allowed, or the full QWERTY keyboard when PIN is disabled
    /// (cold-boot root LoginWindow or user opted into QWERTY-only). A single
    /// tap is left to the native field.
    public static func summonedByFieldGesture(
        _ gesture: OPDLockFieldGesture,
        pinAllowed: Bool
    ) -> OPDLockUnlockSurfaceState? {
        guard gesture == .doubleTap else { return nil }
        return pinAllowed ? .pin : .qwerty
    }

    /// Convenience overload matching legacy session-only callers.
    public static func summonedByFieldGesture(
        _ gesture: OPDLockFieldGesture,
        isLoginWindowSession: Bool = false
    ) -> OPDLockUnlockSurfaceState? {
        summonedByFieldGesture(gesture, pinAllowed: !isLoginWindowSession)
    }

    /// Enforces PIN-availability restrictions: when PIN is disallowed (root
    /// LoginWindow or user toggled native-lock PIN off), any `.pin` request
    /// resolves to `.qwerty`.
    public static func resolved(
        _ requested: OPDLockUnlockSurfaceState,
        pinAllowed: Bool
    ) -> OPDLockUnlockSurfaceState {
        if !pinAllowed && requested == .pin {
            return .qwerty
        }
        return requested
    }

    /// Convenience overload matching legacy session-only callers.
    public static func resolved(
        _ requested: OPDLockUnlockSurfaceState,
        isLoginWindowSession: Bool
    ) -> OPDLockUnlockSurfaceState {
        resolved(requested, pinAllowed: !isLoginWindowSession)
    }

    /// True whenever the desktop `OPDMultiTouchKeyView` must stay hidden.
    /// When the user picks the compact Liquid Glass popover style (or whenever
    /// the PIN/pattern popover is active or collapsing), keeping `keyView`
    /// hidden prevents desktop keys from flashing behind the shrinking popover.
    /// When `.qwerty` is active under a classic `.split` or `.floating` lock
    /// keyboard style, `keyView` is shown instead of the Liquid Glass stage.
    public static func hidesDesktopKeyGrid(
        nativeLockSpaceActive: Bool,
        surface: OPDLockUnlockSurfaceState,
        keyboardStyle: OPDLockScreenKeyboardStyle = .liquidPopover
    ) -> Bool {
        guard nativeLockSpaceActive else { return false }
        if surface == .qwerty && keyboardStyle.usesClassicKeyGrid {
            return false
        }
        return true
    }
}

/// Pure user-preference policy for native lock-screen floating popover triggers
/// (edge toggle capsule and password-field double-tap). Shared by
/// `OPDKeyboardController` and Gate C unit tests.
public enum OPDNativeLockPopoverPrefsPolicy {
    /// Whether PIN / pattern unlock surfaces may be offered in this lock
    /// session. Cold-boot root LoginWindow sessions always disable PIN; in Aqua
    /// user sessions the user can also opt out (`userPinEnabled == false`) to
    /// use full QWERTY only.
    public static func allowsPinUnlock(
        isLoginWindowSession: Bool,
        userPinEnabled: Bool = true
    ) -> Bool {
        !isLoginWindowSession && userPinEnabled
    }

    /// Effective full-password keyboard style for the lock session. Cold-boot
    /// root LoginWindow sessions keep the compact Liquid Glass popover so they
    /// never depend on per-user preferences.
    public static func effectiveKeyboardStyle(
        configured: OPDLockScreenKeyboardStyle,
        isLoginWindowSession: Bool
    ) -> OPDLockScreenKeyboardStyle {
        isLoginWindowSession ? .liquidPopover : configured
    }

    /// Whether the 48 pt edge toggle capsule should be mounted while in the
    /// native lock space. Root LoginWindow sessions always keep the toggle
    /// mounted so they never lose their sole entry point.
    public static func shouldShowLockToggle(
        showTogglePref: Bool,
        hideOnExternalKeyboard: Bool,
        externalKeyboardConnected: Bool,
        isLoginWindowSession: Bool
    ) -> Bool {
        if isLoginWindowSession { return true }
        guard showTogglePref else { return false }
        if hideOnExternalKeyboard && externalKeyboardConnected { return false }
        return true
    }

    /// Whether a double-tap on the native password field should summon the
    /// floating PIN / QWERTY popover.
    public static func shouldSummonOnFieldDoubleTap(
        doubleTapPref: Bool,
        hideOnExternalKeyboard: Bool,
        externalKeyboardConnected: Bool
    ) -> Bool {
        guard doubleTapPref else { return false }
        if hideOnExternalKeyboard && externalKeyboardConnected { return false }
        return true
    }
}

/// Gesture classification for taps landing on the native lock-screen password
/// field. Only the double tap is ours; the single tap belongs to the native
/// field (focus / caret), so it must NOT summon anything.
public enum OPDLockFieldGesture: Equatable, Sendable {
    case singleTap
    case doubleTap

    /// Classifies a tap burst: two taps within `[minInterval, maxInterval]`
    /// seconds on nearby points (within `maxDrift` pt) count as a double tap.
    /// Rejects negative/out-of-order timestamps (`now < lastAt`) and sub-40 ms
    /// duplicate edges from multi-source touch monitors.
    public static func classify(
        lastTapAt: TimeInterval?, now: TimeInterval,
        lastPoint: CGPoint?, point: CGPoint,
        minInterval: TimeInterval = 0.04,
        maxInterval: TimeInterval = 0.48,
        maxDrift: CGFloat = 56
    ) -> OPDLockFieldGesture {
        if let lastAt = lastTapAt, let lastPt = lastPoint {
            let dt = now - lastAt
            if dt >= minInterval, dt <= maxInterval,
               abs(point.x - lastPt.x) <= maxDrift,
               abs(point.y - lastPt.y) <= maxDrift {
                return .doubleTap
            }
        }
        return .singleTap
    }
}

/// Pure decision for what a lock-screen notification does when the lock screen is
/// already active. A repeated notification must never collapse a keyboard the user
/// already expanded. (Unlock routing is not modelled here: production leaves the
/// lock space through `OPDLockScreenHostReconcile.shouldLeave`, which the host
/// reconcile suite covers.)
public enum OPDLockScreenNotificationAction: Equatable, Sendable {
    case enter
    case alreadyActive

    public static func onLocked(alreadyActive: Bool) -> OPDLockScreenNotificationAction {
        alreadyActive ? .alreadyActive : .enter
    }
}

/// Pure decisions for where the keyboard lives while the screen is locked.
/// Shared by the desktop lock-notification handler, the root login-window
/// launch path and the Gate C unit tests.
public enum OPDLockScreenKeyboardEntryPolicy {
    /// - `true`: host the keyboard in the native lock space.
    /// - `false`: OPDUnlock is on, so the lock switches to its login window and our
    ///   keyboard must stay out of the native lock space.
    /// - `nil`: the AuthDB state is unknown (cache not warmed). The caller resolves
    ///   it with a daemon lookup first; an unresolved answer never hosts.
    public static func shouldEnterNativeLockSpace(preferNativeAqua: Bool, authdbEnabled: Bool?) -> Bool? {
        if preferNativeAqua { return true }
        guard let enabled = authdbEnabled else { return nil }
        return !enabled
    }
}

/// What the desktop does with the keyboard when the session locks.
public enum OPDLockKeyboardPlacement: Equatable, Sendable {
    /// Host our keyboard in the native lock space.
    case hostInNativeLockSpace
    /// OPDUnlock is on: our keyboard stays out, and the legacy switch hands the
    /// lock over to the OPDUnlock login window.
    case switchToLoginWindow
    /// The keyboard is already hosted in the lock space; a repeated lock
    /// notification must not collapse it.
    case alreadyHosted
    /// The AuthDB state is unresolved (daemon installed but no reply yet):
    /// do nothing — never host, never switch. A later cycle re-routes.
    case blocked
}

/// Pure routing for one lock notification. The OPDUnlock switch is reachable
/// only through here, so a policy change can never silently drop it.
public enum OPDLockKeyboardRoutingPolicy {
    /// - Parameter authdbEnabled: `nil` when the AuthDB answer is not in yet
    ///   (cache cold and the daemon lookup still running or failed). An
    ///   unresolved answer must never host the keyboard: with OPDUnlock
    ///   installed that would layer it under/over the OPDUnlock plugin.
    public static func onSessionLocked(
        preferNativeAqua: Bool,
        authdbEnabled: Bool?,
        alreadyHosted: Bool
    ) -> OPDLockKeyboardPlacement {
        if preferNativeAqua {
            return OPDLockScreenNotificationAction.onLocked(alreadyActive: alreadyHosted) == .enter
                ? .hostInNativeLockSpace : .alreadyHosted
        }
        // An unresolved answer (nil) must never host the keyboard: with
        // OPDUnlock installed that would layer it under/over the plugin.
        guard let enabled = authdbEnabled else {
            return alreadyHosted ? .alreadyHosted : .blocked
        }
        if enabled {
            // Confirmed on with our keyboard wrongly hosted (stale host):
            // report the switch target; the caller hides before switching.
            return .switchToLoginWindow
        }
        return OPDLockScreenNotificationAction.onLocked(alreadyActive: alreadyHosted) == .enter
            ? .hostInNativeLockSpace : .alreadyHosted
    }
}

/// Daemon answer for the root login-window session, where a wrong "off" would
/// layer our capsule over `OPDUnlockPlugin`.
public enum OPDLoginWindowAuthDBState: Equatable, Sendable {
    /// Not asked yet.
    case unresolved
    /// The daemon is installed but did not answer.
    case queryFailed
    /// The daemon answered off, or is not installed at all.
    case confirmedOff
    /// The daemon answered on.
    case confirmedOn

    /// True only with a confirmed answer that nothing else draws the login
    /// window keyboard.
    public var hostsKeyboard: Bool { self == .confirmedOff }

    /// State after a `status` reply. A daemon that is not installed is a
    /// confirmed "off": nothing else draws the login-window keyboard.
    public static func afterReply(replied: Bool, daemonInstalled: Bool, authdbEnabled: Bool) -> OPDLoginWindowAuthDBState {
        guard replied else { return daemonInstalled ? .queryFailed : .confirmedOff }
        return authdbEnabled ? .confirmedOn : .confirmedOff
    }
}

/// What the keyboard does after a display wake.
public enum OPDWakeLockAction: Equatable, Sendable {
    /// Do nothing: the session lock state is unreadable.
    case none
    /// The session is verifiably locked: route the keyboard as for a lock.
    case routeAsLocked
    /// The session is verifiably unlocked: tear a stale lock-space host down.
    case leaveLockSpace
}

/// Pure policy for the display-wake handler.
public enum OPDWakeLockPolicy {
    public static func action(for snapshot: OPDSessionLockSnapshot) -> OPDWakeLockAction {
        switch snapshot {
        case .valid(let onConsole, let screenIsLocked):
            // Off-console snapshots describe another session's lock state and
            // are not ours to act on.
            guard onConsole else { return .none }
            return screenIsLocked ? .routeAsLocked : .leaveLockSpace
        case .unknown:
            return .none
        }
    }
}
/// Pure guard deciding whether the keyboard view may publish/show state after the
/// lock-screen window failed to attach. Showing a keyboard that is not on screen
/// would publish touch rects the user cannot see.
public enum OPDLockScreenAttachOutcome: Equatable, Sendable {
    case attached
    case failed
}

/// Reconciles a lock-space keyboard host with the real session lock state.
/// An unlock notification can be dropped (sleep/wake, off-console switch), which
/// would otherwise leave the controller permanently hosted in the private
/// lock-screen space and silently break desktop summoning (double-tap/toggle).
public enum OPDLockScreenHostReconcile {
    /// True when a lock-space host must be torn down because the session is
    /// verifiably on-console and unlocked.
    public static func shouldLeave(lockActive: Bool, onConsole: Bool, screenIsLocked: Bool) -> Bool {
        lockActive && onConsole && !screenIsLocked
    }
}

public enum OPDLockScreenVisibilityPolicy {
    /// Commits visible state only when the keyboard is actually attached in the lock space.
    public static func shouldCommitVisible(lockActive: Bool, attach: OPDLockScreenAttachOutcome) -> Bool {
        if !lockActive { return true }
        return attach == .attached
    }
}

/// Root (login-window) sessions host the keyboard in the native lock space and must
/// never auto-summon it: focus tracking, SecureEventInput and double-tap summoning are
/// all gated off, so only the 48 pt lock-screen toggle can expand the keyboard.
/// Overrides are in-memory only — the logged-in user's defaults domain must stay untouched.
public enum OPDLockScreenAutoPopupPolicy {
    public static func effective(configured: Bool, isLoginWindowSession: Bool) -> Bool {
        isLoginWindowSession ? false : configured
    }

    public static func shouldPersist(isLoginWindowSession: Bool) -> Bool {
        !isLoginWindowSession
    }
}

// MARK: - Lock-screen PIN pad entry state
//
// The lock-screen PIN pad types into the native Aqua password field via the
// same HID path as the QWERTY keyboard: every digit becomes an HID report and macOS
// itself verifies the PIN (the account password is the digit string). These
// decisions are pure so the host-side Gate C suite can replay them without AppKit.

/// What one PIN key press resolves to on the HID injection path.
public enum OPDLockPinEntryAction: Equatable, Sendable {
    /// Append a digit (payload is the digit character).
    case appendDigit(String)
    /// Delete the last entered digit.
    case delete
    /// Submit the entered PIN to the native password field (HID enter).
    case submit
    /// Ignore: the entry buffer is full, verifying, or empty-delete.
    case none
}

/// Pure entry buffer for the lock-screen PIN pad.
///
/// The pad never verifies the PIN itself — macOS does, through the native
/// password field. The buffer only decides when an HID "enter" must be
/// synthesized, which is when the configured PIN length is reached (auto-submit,
/// matching the iOS-style keypad the mockup shows).
public struct OPDLockPinEntryBuffer: Equatable, Sendable {
    public let pinLength: Int
    public private(set) var digits: String

    /// The supported PIN length range; every entry point (preference read,
    /// remote command, constructor) clamps through `normalizePinLength` so the
    /// panel and the pure core can never disagree.
    public static let pinLengthRange = 4...8

    /// Clamps a raw configured length into `pinLengthRange`.
    public static func normalizePinLength(_ raw: Int) -> Int {
        min(max(raw, pinLengthRange.lowerBound), pinLengthRange.upperBound)
    }

    public init(pinLength: Int, digits: String = "") {
        self.pinLength = Self.normalizePinLength(pinLength)
        // A shrunken length keeps the newest digits (the tail of the string).
        let overflow = digits.count - self.pinLength
        self.digits = overflow > 0 ? String(digits.suffix(self.pinLength)) : digits
    }

    /// Allowed PIN digits, in keypad order 1..9 then 0.
    public static let keypadDigits: [String] = ["1", "2", "3", "4", "5", "6", "7", "8", "9", "0"]

    public var isFull: Bool { digits.count >= pinLength }

    /// Resolves one keypad tap into an HID action. A tap on a full buffer is
    /// ignored (the PIN is auto-submitted the moment it fills), and a delete on
    /// an empty buffer is a no-op.
    public func action(forTap key: OPDLockPinEntryKey) -> OPDLockPinEntryAction {
        switch key {
        case .digit(let d):
            guard digits.count < pinLength else { return .none }
            return .appendDigit(d)
        case .delete:
            return digits.isEmpty ? .none : .delete
        }
    }

    /// Applies an action and returns the next buffer state together with the
    /// synthesized submit: appending the digit that fills the buffer auto-submits.
    public func applying(_ action: OPDLockPinEntryAction) -> (buffer: OPDLockPinEntryBuffer, submits: Bool) {
        switch action {
        case .appendDigit(let d):
            var next = self
            next.digits.append(d)
            return (next, next.isFull)
        case .delete:
            var next = self
            if !next.digits.isEmpty { next.digits.removeLast() }
            return (next, false)
        case .submit, .none:
            return (self, false)
        }
    }

    /// State after macOS rejected the PIN (native password field shake /
    /// re-prompt): the buffer restarts empty so the dots collapse.
    public func afterReject() -> OPDLockPinEntryBuffer {
        OPDLockPinEntryBuffer(pinLength: pinLength)
    }
}

/// One key on the lock-screen PIN keypad.
public enum OPDLockPinEntryKey: Equatable, Sendable {
    case digit(String)
    case delete

    public static func digitKeys() -> [OPDLockPinEntryKey] {
        OPDLockPinEntryBuffer.keypadDigits.map(OPDLockPinEntryKey.digit)
    }
}

// MARK: - Lock-screen unlock panel status (opd-unlockd subset)

/// The slice of the opd-unlockd status the three-mode lock-screen unlock
/// panel needs. Kept here (AppKit/SwiftUI-free) so the host Gate C tests
/// cover the parsing and fallback rules.
public struct OPDLockUnlockStatus: Equatable, Sendable {
    public var username: String = "macos"
    public var pinEnabled: Bool = false
    public var pinLength: Int = 4
    public var patternEnabled: Bool = false
    public var defaultMode: String = "pin"
    public var hidePattern: Bool = false
    public var failCount: Int = 0
    public var cooldownRemaining: Int = 0
    public var triesUntilNextLock: Int = 5
    public var forceNativePassword: Bool = false
    public var vaultCorrupt: Bool = false

    public init() {}

    /// Parses the daemon's status JSON dictionary. A nil dictionary (daemon
    /// down / RPC failure) forces the native-password fallback; a vault
    /// with no PIN and no pattern enabled does the same.
    public static func parse(_ dict: [String: Any]?) -> OPDLockUnlockStatus {
        var m = OPDLockUnlockStatus()
        guard let dict else {
            m.forceNativePassword = true
            m.vaultCorrupt = true
            return m
        }
        if let v = dict["username"] as? String, !v.isEmpty { m.username = v }
        if let v = dict["pinEnabled"] as? Bool { m.pinEnabled = v }
        if let v = dict["pinLength"] as? Int, v >= 4, v <= 8 { m.pinLength = v }
        if let v = dict["patternEnabled"] as? Bool { m.patternEnabled = v }
        if let v = dict["defaultMode"] as? String { m.defaultMode = v }
        if let v = dict["hidePattern"] as? Bool { m.hidePattern = v }
        if let v = dict["failCount"] as? Int { m.failCount = v }
        if let v = dict["cooldownRemaining"] as? Int { m.cooldownRemaining = v }
        if let v = dict["triesUntilNextLock"] as? Int { m.triesUntilNextLock = v }
        if let v = dict["forceNativePassword"] as? Bool { m.forceNativePassword = v }
        if let v = dict["vaultCorrupt"] as? Bool { m.vaultCorrupt = v }
        if !m.pinEnabled && !m.patternEnabled { m.forceNativePassword = true }
        return m
    }

    /// Returns a copy with `forceNativePassword` escalated to `true` after a
    /// terminal auth failure so controller, morph stage, and QWERTY toggle stay
    /// in lockstep without bouncing back to a locked PIN surface. Set
    /// `vaultCorrupt: true` for transport/vault errors so a repeat lock
    /// notification can self-heal once `opd-unlockd` recovers.
    public func forcingNativePassword(vaultCorrupt markCorrupt: Bool = false) -> OPDLockUnlockStatus {
        var copy = self
        copy.forceNativePassword = true
        if markCorrupt {
            copy.vaultCorrupt = true
        }
        return copy
    }
}

/// Selects the deadlock-free, Secure-Input-safe source for reading hardware Caps
/// Lock state. Root LoginWindow sessions MUST NEVER touch `CGEventSource.flagsState`
/// (deadlocks inside SkyLight's `CGSEventSourceShutdown` mutex), and Secure Event
/// Input masks `CGEventSource` modifier flags to 0.
public enum OPDLockCapsLockProbeSource: Equatable, Sendable {
    case iohidModifierLockState
    case cgEventSourceFlags
}

public enum OPDLockCapsLockProbePolicy: Equatable, Sendable {
    public static func preferredSource(
        isLoginWindowSession: Bool,
        secureInputEnabled: Bool
    ) -> OPDLockCapsLockProbeSource {
        if isLoginWindowSession || secureInputEnabled {
            return .iohidModifierLockState
        }
        return .cgEventSourceFlags
    }
}

/// Gates raw HID PIN entry while `queryLockUnlockStatus()` is still in flight
/// (`lockUnlockStatus == nil`). Once the daemon responds (or fails via
/// `OPDLockUnlockStatus.parse(nil)`), `hasUnlockStatus` is true and either the
/// vault panel or QWERTY owns input — raw PIN digits must NEVER be injected
/// straight into the macOS password box during the loading window.
public enum OPDLockStatusLoadingPolicy: Equatable, Sendable {
    public static func allowsRawHidPinInput(hasUnlockStatus: Bool) -> Bool {
        false
    }

    public static func isPinPadInteractive(hasUnlockStatus: Bool) -> Bool {
        hasUnlockStatus
    }
}

/// One serialized USB HID key press/release pulse for the lock-screen virtual
/// keyboard / fallback PIN pad.
public struct OPDLockHidPulse: Equatable, Sendable {
    public let mods: UInt8
    public let usage: UInt8
    public let holdMs: Int
    public let gapMs: Int

    public init(mods: UInt8, usage: UInt8, holdMs: Int = 16, gapMs: Int = 14) {
        self.mods = mods
        self.usage = usage
        self.holdMs = holdMs
        self.gapMs = gapMs
    }
}

/// Pure FIFO pulse queue with monotonic drain-generation ownership shared by
/// lock-screen manual QWERTY taps and fallback PIN taps so rapid or repeated
/// keystrokes (`"11"`, `"ss"`) are strictly serialized and a cancelled drain
/// task waking late can NEVER clear a newer consumer's key or clobber its handle.
public struct OPDLockHidPulseQueue: Equatable, Sendable {
    private var pending: [OPDLockHidPulse] = []
    public private(set) var drainGeneration: UInt64 = 0
    public private(set) var activeDrainGeneration: UInt64? = nil

    public init() {}

    public var count: Int { pending.count }
    public var isEmpty: Bool { pending.isEmpty }
    public var isDraining: Bool { activeDrainGeneration != nil }

    /// Appends pulses and returns a fresh drain generation when a new single
    /// consumer task should be launched, or `nil` when an active consumer
    /// already owns draining.
    public mutating func enqueue(_ pulses: [OPDLockHidPulse]) -> UInt64? {
        guard !pulses.isEmpty else { return nil }
        pending.append(contentsOf: pulses)
        if activeDrainGeneration == nil {
            drainGeneration &+= 1
            activeDrainGeneration = drainGeneration
            return drainGeneration
        }
        return nil
    }

    public mutating func dequeueNext(for generation: UInt64) -> OPDLockHidPulse? {
        guard activeDrainGeneration == generation, !pending.isEmpty else { return nil }
        return pending.removeFirst()
    }

    public func ownsDrain(_ generation: UInt64) -> Bool {
        activeDrainGeneration == generation
    }

    public mutating func finishDrain(_ generation: UInt64) {
        if activeDrainGeneration == generation {
            activeDrainGeneration = nil
        }
    }

    /// Flushes all pending pulses and invalidates the active drain generation.
    /// Returns `true` if a consumer was active so the caller clears HID keys once.
    @discardableResult
    public mutating func cancelAll() -> Bool {
        let wasDraining = (activeDrainGeneration != nil)
        pending.removeAll(keepingCapacity: false)
        if wasDraining {
            drainGeneration &+= 1
            activeDrainGeneration = nil
        }
        return wasDraining
    }
}

/// Pure reply delivery guard for in-flight `verify_pin` / `verify_pattern` RPCs:
/// prevents a late failure from auto-summoning QWERTY after the user dismissed
/// the popover, and prevents a late success from injecting into a user who
/// already switched to manual QWERTY entry.
public enum OPDLockVerifyReplyDisposition: Equatable, Sendable {
    case deliver
    case drop
}

/// State updates that must still propagate to the controller / pre-mounted stage
/// model when a failed `verify_pin` / `verify_pattern` RPC returns after the
/// user dismissed the popover or switched to QWERTY mid-verify.
public struct OPDLockDroppedVerifyEffects: Equatable, Sendable {
    public let bumpLockoutGeneration: Bool
    public let escalateForceNative: Bool
    public let markVaultCorrupt: Bool

    public init(bumpLockoutGeneration: Bool, escalateForceNative: Bool, markVaultCorrupt: Bool) {
        self.bumpLockoutGeneration = bumpLockoutGeneration
        self.escalateForceNative = escalateForceNative
        self.markVaultCorrupt = markVaultCorrupt
    }
}

public enum OPDLockVerifyReplyPolicy: Equatable, Sendable {
    public static func disposition(
        taskCancelled: Bool,
        nativeLockSpaceActive: Bool,
        cycleMatches: Bool,
        verifyMatches: Bool,
        isVisible: Bool,
        activeSurface: OPDLockUnlockSurfaceState
    ) -> OPDLockVerifyReplyDisposition {
        guard !taskCancelled,
              nativeLockSpaceActive,
              cycleMatches,
              verifyMatches,
              isVisible,
              activeSurface == .pin else {
            return .drop
        }
        return .deliver
    }

    /// Side effects that must STILL be synchronized to the controller/model
    /// when a verify RPC completes after the user dismissed or switched
    /// surfaces (`.drop`), as long as the same lock cycle is still active AND
    /// no newer verify submission (or healthy daemon recovery) has superseded
    /// this request. Superseded requests (`isLatestSubmittedVerify == false`)
    /// MUST apply zero side effects so a hung/reordered older RPC can never
    /// clobber a newer cooldown or kick an active verification/unlock to QWERTY.
    public static func droppedVerifyEffects(
        outcomeOk: Bool,
        errorCode: String?,
        forceNativeFlag: Bool,
        hasLockoutFields: Bool,
        nativeLockSpaceActive: Bool,
        cycleMatches: Bool,
        isLatestSubmittedVerify: Bool
    ) -> OPDLockDroppedVerifyEffects {
        guard !outcomeOk, nativeLockSpaceActive, cycleMatches, isLatestSubmittedVerify else {
            return OPDLockDroppedVerifyEffects(
                bumpLockoutGeneration: false,
                escalateForceNative: false,
                markVaultCorrupt: false
            )
        }
        let corrupt = (errorCode == "vault_corrupt" || errorCode == "daemon_unreachable")
        let escalate = forceNativeFlag || corrupt ||
            errorCode == "system_password_changed" ||
            errorCode == "helper_unrecognised"
        return OPDLockDroppedVerifyEffects(
            bumpLockoutGeneration: hasLockoutFields,
            escalateForceNative: escalate,
            markVaultCorrupt: corrupt
        )
    }
}

/// Pure PIN entry & banner state machine shared by `OPDLockUnlockPanel` and
/// Gate C host tests. Guarantees:
/// 1. Typing any digit or pressing delete clears any non-cooldown error/hint
///    banner so PIN progress dots are never permanently hidden behind a stale
///    pill after a wrong attempt or timeout.
/// 2. Dismissing / hiding the popover always wipes `enteredPin` (preventing a
///    full-length wedged keypad after mid-verify dismiss and preventing stale
///    prefix concatenation/memory retention) while preserving an active
///    cooldown banner.
/// 3. Healthy daemon status reconciliation clears stale error banners (such as
///    "已切换至系统密码" after mid-lock daemon recovery) without clobbering
///    active cooldowns or pending delayed switches.
public struct OPDLockUnlockEntryState: Equatable, Sendable {
    public var enteredPin: String
    public var bannerMessage: String

    public init(enteredPin: String = "", bannerMessage: String = "") {
        self.enteredPin = enteredPin
        self.bannerMessage = bannerMessage
    }

    /// Appends one digit while entry is unlocked; clears any stale non-cooldown
    /// banner so the PIN dots immediately reappear. Returns `true` when
    /// `enteredPin` reaches `autoSubmitLength` and should auto-submit.
    @discardableResult
    public mutating func appendDigit(
        _ digit: String,
        maxLength: Int,
        autoSubmitLength: Int?,
        entryLocked: Bool
    ) -> Bool {
        guard !entryLocked, enteredPin.count < maxLength else { return false }
        bannerMessage = ""
        enteredPin.append(digit)
        if let autoLen = autoSubmitLength, enteredPin.count == autoLen {
            return true
        }
        return false
    }

    /// Removes the last entered digit (if any) and clears stale non-cooldown
    /// error banners while entry is unlocked.
    public mutating func deleteLast(entryLocked: Bool) {
        guard !entryLocked else { return }
        if !enteredPin.isEmpty {
            enteredPin.removeLast()
        }
        bannerMessage = ""
    }

    /// Called when the unlock popover is dismissed/hidden: always wipes
    /// `enteredPin` and clears non-cooldown banners while preserving an active
    /// cooldown countdown banner.
    public mutating func clearForDismiss(hasActiveCooldown: Bool) {
        enteredPin = ""
        if !hasActiveCooldown {
            bannerMessage = ""
        }
    }

    /// Called on `statusSyncKey` reconciliation: when the daemon reports a
    /// non-forced state with no active cooldown and no pending delayed switch,
    /// replaces stale error banners (e.g. "已切换至系统密码") with either the
    /// live remaining-tries hint or an empty banner so PIN dots stay visible.
    public mutating func reconcileForStatusSync(
        forceNative: Bool,
        hasActiveCooldown: Bool,
        hasPendingDelayedSwitch: Bool,
        failCount: Int,
        triesUntilNextLock: Int
    ) {
        guard !forceNative, !hasActiveCooldown, !hasPendingDelayedSwitch else { return }
        if failCount > 0 && triesUntilNextLock > 0 {
            bannerMessage = "剩余 \(triesUntilNextLock) 次机会"
        } else {
            bannerMessage = ""
        }
    }
}

/// Pure lifecycle transition actions when switching between the Liquid Glass
/// PIN/pattern stage and the classic AppKit split/floating `OPDMultiTouchKeyView`.
public struct OPDLockClassicTransitionActions: Equatable, Sendable {
    public let suspendClassicAudio: Bool
    public let resumeClassicAudio: Bool
    public let refreshCapsLock: Bool
    public let stagePresented: Bool

    public init(
        suspendClassicAudio: Bool,
        resumeClassicAudio: Bool,
        refreshCapsLock: Bool = false,
        stagePresented: Bool
    ) {
        self.suspendClassicAudio = suspendClassicAudio
        self.resumeClassicAudio = resumeClassicAudio
        self.refreshCapsLock = refreshCapsLock
        self.stagePresented = stagePresented
    }
}

public enum OPDLockClassicTransitionPolicy: Equatable, Sendable {
    public static func actions(
        fromClassic: Bool,
        toClassic: Bool,
        keySoundEnabled: Bool
    ) -> OPDLockClassicTransitionActions {
        if !fromClassic && toClassic {
            return OPDLockClassicTransitionActions(
                suspendClassicAudio: false,
                resumeClassicAudio: keySoundEnabled,
                refreshCapsLock: true,
                stagePresented: false
            )
        }
        if fromClassic && !toClassic {
            return OPDLockClassicTransitionActions(
                suspendClassicAudio: true,
                resumeClassicAudio: false,
                refreshCapsLock: false,
                stagePresented: true
            )
        }
        return OPDLockClassicTransitionActions(
            suspendClassicAudio: false,
            resumeClassicAudio: false,
            refreshCapsLock: false,
            stagePresented: !toClassic
        )
    }

    /// Classic split/floating lock keyboard bypasses `show()`, so its entry path
    /// must explicitly refresh hardware Caps Lock via `IOHIDGetModifierLockState`
    /// (Secure Event Input swallows global `.flagsChanged`).
    public static func shouldRefreshCapsLockOnShow(showClassic: Bool) -> Bool {
        showClassic
    }
}

/// Pure animation interruption policy when `showNativeLockPopover` fires while
/// a previous dismiss animation is still running on `containerView.layer`.
public enum OPDLockPopoverInterruptPolicy: Equatable, Sendable {
    /// Only reuse the layer's live presentation transform/opacity when
    /// re-opening the exact same lock-popover morphology and window size
    /// mid-dismiss. Switching between classic split/floating and the Liquid
    /// Glass stage (or resizing the panel) invalidates the old coordinate space
    /// and must start a fresh entrance animation.
    public static func shouldReusePresentationTransform(
        wasWindowVisible: Bool,
        frameChanged: Bool,
        wasClassic: Bool,
        targetClassic: Bool
    ) -> Bool {
        wasWindowVisible && !frameChanged && wasClassic == targetClassic
    }
}

/// Monotonic double-tap window policy for the lock-screen compact QWERTY Shift
/// key (`0 <= dt < 0.35s`), immune to NTP wall-clock step-backs.
public enum OPDLockShiftDoubleTapPolicy: Equatable, Sendable {
    public static let maxInterval: TimeInterval = 0.35

    public static func isDoubleTap(previousTimestamp: TimeInterval?, now: TimeInterval) -> Bool {
        guard let previousTimestamp else { return false }
        let dt = now - previousTimestamp
        return dt >= 0 && dt < maxInterval
    }
}

/// Scoped clear policy for the Control Center unlock settings transient
/// password/PIN editor: only the owning main window's close/hide/tab-leave
/// clears plaintext fields; unrelated in-process windows (face enroll, sheets,
/// alerts) must never wipe the user's in-progress form.
public enum OPDUnlockSettingsEditorClearPolicy: Equatable, Sendable {
    public static func shouldClearTransientEditor(closingWindowMatchesMain: Bool) -> Bool {
        closingWindowMatchesMain
    }
}

/// Pure lock-screen password HID injection guard: every pulse (including the
/// leading ⌘A + ⌫ clear and trailing Return) must observe a live on-console
/// locked Aqua session with Secure Event Input active so an unlock race can
/// never inject clear/password/Return into a foreground desktop application.
public enum OPDLockPasswordInjectionPolicy: Equatable, Sendable {
    public static func shouldContinueInjection(
        nativeLockSpaceActive: Bool,
        isLoginWindowSession: Bool,
        sessionSnapshot: OPDSessionLockSnapshot,
        secureInputEnabled: Bool
    ) -> Bool {
        guard nativeLockSpaceActive, !isLoginWindowSession, secureInputEnabled else {
            return false
        }
        if case .valid(let onConsole, let screenIsLocked) = sessionSnapshot {
            return onConsole && screenIsLocked
        }
        return false
    }
}

/// Unlock surface selector for the lock-screen panel: PIN digits, 9-grid
/// pattern, or the full character password.
public enum OPDLockUnlockMode: String, Equatable, Sendable {
    case pin
    case pattern
    case password

    /// Maps the daemon's defaultMode ("pin"|"pattern") to a mode that is
    /// actually enabled, falling back through pin → pattern → password.
    /// A bruteforce tier that already forced the native password wins
    /// outright: landing a tier-locked user on the PIN pad only burns one
    /// attempt before the daemon educates them to type the password.
    public static func initial(defaultMode: String, pinEnabled: Bool, patternEnabled: Bool,
                               forceNative: Bool = false) -> OPDLockUnlockMode {
        if forceNative { return .password }
        if defaultMode == "pattern", patternEnabled { return .pattern }
        if defaultMode == "pin", pinEnabled { return .pin }
        if pinEnabled { return .pin }
        if patternEnabled { return .pattern }
        return .password
    }
}

/// Parsed outcome of a `verify_pin` / `verify_pattern` reply from `opd-unlockd`
/// for the native lock-screen keyboard host.
public struct OPDLockVerifyOutcome: Equatable, Sendable {
    public let ok: Bool
    public let errorCode: String?
    public let passwordToInject: String?

    public init(ok: Bool, errorCode: String?, passwordToInject: String?) {
        self.ok = ok
        self.errorCode = errorCode
        self.passwordToInject = passwordToInject
    }
}

/// Mirrors the controller's daemon-reply routing: a nil reply (dead socket,
/// dead daemon) must map to the dedicated "daemon_unreachable" banner code
/// instead of a generic retry, and an `ok == true` reply whose password was
/// withheld (session unlocked mid-verify) must fail cleanly with
/// `"lock_host_inactive"` instead of hanging the UI in an unlocking pulse.
public enum OPDLockVerifyErrorRouting: Equatable, Sendable {
    public static func errorCode(reply: [String: Any]?, reportedError: String?) -> String? {
        if let reportedError { return reportedError }
        if reply == nil { return "daemon_unreachable" }
        return nil
    }

    public static func outcome(reply: [String: Any]?) -> OPDLockVerifyOutcome {
        guard let reply else {
            return OPDLockVerifyOutcome(ok: false, errorCode: "daemon_unreachable", passwordToInject: nil)
        }
        let ok = (reply["ok"] as? Bool) ?? false
        let reportedError = reply["error"] as? String
        if !ok {
            return OPDLockVerifyOutcome(
                ok: false,
                errorCode: errorCode(reply: reply, reportedError: reportedError),
                passwordToInject: nil
            )
        }
        if let pass = reply["password"] as? String, !pass.isEmpty {
            return OPDLockVerifyOutcome(ok: true, errorCode: nil, passwordToInject: pass)
        }
        return OPDLockVerifyOutcome(ok: false, errorCode: "lock_host_inactive", passwordToInject: nil)
    }
}

/// Pure state & sleep-aware cooldown helpers shared by `OPDLockUnlockPanel`,
/// `OPDKeyboardController`, and Gate C host tests.
public enum OPDLockUnlockPanelStatePolicy: Equatable, Sendable {
    /// Resolves the active sub-mode for `OPDLockUnlockPanel` across initial
    /// presentation and mid-lock daemon status updates (e.g., vault recovery or
    /// late `forceNativePassword`). Never falls back to `.pattern` when neither
    /// PIN nor pattern is enabled.
    public static func resolvedDisplayMode(
        current: OPDLockUnlockMode,
        pinEnabled: Bool,
        patternEnabled: Bool,
        defaultMode: String,
        forceNative: Bool,
        hasPendingDelayedSwitch: Bool = false
    ) -> OPDLockUnlockMode {
        // While a 420 ms error-banner beat is pending before morphing to QWERTY,
        // keep the active PIN/pattern view mounted so pattern mode never flashes
        // into a PIN keypad right before morphing.
        if hasPendingDelayedSwitch && (current == .pin || current == .pattern) {
            return current
        }
        if forceNative || (!pinEnabled && !patternEnabled) {
            return .password
        }
        if current == .pin && pinEnabled { return .pin }
        if current == .pattern && patternEnabled { return .pattern }
        return OPDLockUnlockMode.initial(
            defaultMode: defaultMode,
            pinEnabled: pinEnabled,
            patternEnabled: patternEnabled,
            forceNative: forceNative
        )
    }

    /// True when a newly landed daemon status leaves no valid PIN/pattern
    /// surface, so an open `.pin` card must switch immediately to `.qwerty`.
    public static func shouldAutoSwitchToQwerty(status: OPDLockUnlockStatus) -> Bool {
        status.forceNativePassword || (!status.pinEnabled && !status.patternEnabled)
    }

    /// Sleep-aware remaining cooldown seconds computed against an absolute
    /// deadline (`TimeInterval`), avoiding tick-decrement freeze across sleep.
    public static func cooldownRemainingSeconds(deadline: TimeInterval?, now: TimeInterval) -> Int {
        guard let deadline else { return 0 }
        let rem = deadline - now
        return rem > 0 ? Int(ceil(rem)) : 0
    }

    /// True only when a daemon verify reply actually carries lockout counters,
    /// so transport/session errors (`daemon_unreachable`, `lock_host_inactive`)
    /// never zero out `model.lockout*` and trigger resurrection of stale
    /// initial cooldowns.
    public static func replyCarriesLockoutFields(_ reply: [String: Any]?) -> Bool {
        guard let reply else { return false }
        return reply["failCount"] != nil || reply["cooldownRemaining"] != nil
    }

    /// True when a `statusSyncKey` update on the pre-mounted unlock panel may
    /// morph straight to QWERTY (must NEVER summon while collapsed/hidden or
    /// cut short an active error-banner beat before a delayed force-native switch).
    public static func shouldAutoSwitchOnStatusChange(
        reconciled: OPDLockUnlockMode,
        isPresented: Bool,
        hasPendingDelayedSwitch: Bool
    ) -> Bool {
        reconciled == .password && isPresented && !hasPendingDelayedSwitch
    }
}

/// Complete US-ANSI USB HID Keyboard/Keypad usage table (Page 0x07) for all 95
/// printable ASCII scalars (`0x20`...`0x7E`). Shared by the lock-screen vault
/// password injector and the lock-screen floating QWERTY popover so any
/// alphanumeric or symbolic macOS password travels purely over the kernel HID
/// bridge (which SecurityAgent accepts reliably on the lock screen).
/// When `capsLockOn == true`, Shift is inverted for ASCII letters (`a-z`/`A-Z`)
/// so macOS HID produces the exact intended letter case without toggling the
/// user's hardware Caps Lock state.
public enum OPDLockAsciiHidMap {
    public static let shiftMod: UInt8 = 0x02

    public static func hidUsage(for scalar: Unicode.Scalar, capsLockOn: Bool = false) -> (mods: UInt8, usage: UInt8)? {
        switch scalar {
        case "a"..."z":
            return (capsLockOn ? shiftMod : 0, UInt8(0x04 + scalar.value - Unicode.Scalar("a").value))
        case "A"..."Z":
            return (capsLockOn ? 0 : shiftMod, UInt8(0x04 + scalar.value - Unicode.Scalar("A").value))
        case "1"..."9":
            return (0, UInt8(0x1E + scalar.value - Unicode.Scalar("1").value))
        case "0": return (0, 0x27)
        case "!": return (shiftMod, 0x1E)
        case "@": return (shiftMod, 0x1F)
        case "#": return (shiftMod, 0x20)
        case "$": return (shiftMod, 0x21)
        case "%": return (shiftMod, 0x22)
        case "^": return (shiftMod, 0x23)
        case "&": return (shiftMod, 0x24)
        case "*": return (shiftMod, 0x25)
        case "(": return (shiftMod, 0x26)
        case ")": return (shiftMod, 0x27)
        case " ": return (0, 0x2C)
        case "-": return (0, 0x2D)
        case "_": return (shiftMod, 0x2D)
        case "=": return (0, 0x2E)
        case "+": return (shiftMod, 0x2E)
        case "[": return (0, 0x2F)
        case "{": return (shiftMod, 0x2F)
        case "]": return (0, 0x30)
        case "}": return (shiftMod, 0x30)
        case "\\": return (0, 0x31)
        case "|": return (shiftMod, 0x31)
        case ";": return (0, 0x33)
        case ":": return (shiftMod, 0x33)
        case "'": return (0, 0x34)
        case "\"": return (shiftMod, 0x34)
        case "`": return (0, 0x35)
        case "~": return (shiftMod, 0x35)
        case ",": return (0, 0x36)
        case "<": return (shiftMod, 0x36)
        case ".": return (0, 0x37)
        case ">": return (shiftMod, 0x37)
        case "/": return (0, 0x38)
        case "?": return (shiftMod, 0x38)
        default:
            return nil
        }
    }
}
