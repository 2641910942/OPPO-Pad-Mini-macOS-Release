// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit lock-screen policy and per-cycle freeze state machine shared by:
//   - OPDUnlockDaemonClient (Power key, Hall lid, quick lock button,
//     com.apple.screenIsLocked, Ctrl+Cmd+Q, CGSSessionScreenIsLocked watcher)
//   - Host-side unit tests

import Foundation

public let kOPDPreferNativeAquaLockScreenKey = "org.unixnu.opdunlock.preferNativeAquaLockScreen"

/// Preference accessor for the native Aqua lock-screen opt-in (default `false`).
public enum OPDLockScreenPreference {
    public static func isNativeAquaPreferred(in defaults: UserDefaults = .standard) -> Bool {
        defaults.bool(forKey: kOPDPreferNativeAquaLockScreenKey)
    }

    public static func setNativeAquaPreferred(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: kOPDPreferNativeAquaLockScreenKey)
    }
}

/// Pure UI presentation state for `OPDUnlockControlCard`.
public struct OPDUnlockCardPresentation: Equatable, Sendable {
    public let subtitleText: String
    public let showsNativeAquaLockToggle: Bool

    public init(subtitleText: String, showsNativeAquaLockToggle: Bool) {
        self.subtitleText = subtitleText
        self.showsNativeAquaLockToggle = showsNativeAquaLockToggle
    }

    public static func resolve(
        daemonReachable: Bool,
        authdbEnabled: Bool,
        pinEnabled: Bool,
        patternEnabled: Bool,
        defaultMode: String,
        pinLength: Int,
        preferNativeAquaLockScreen: Bool
    ) -> OPDUnlockCardPresentation {
        guard daemonReachable else {
            return OPDUnlockCardPresentation(
                subtitleText: "后台服务未连接",
                showsNativeAquaLockToggle: false
            )
        }
        guard authdbEnabled else {
            let subtitle = (pinEnabled || patternEnabled) ? "已配置 · 未启用" : "未配置"
            return OPDUnlockCardPresentation(
                subtitleText: subtitle,
                showsNativeAquaLockToggle: false
            )
        }
        if preferNativeAquaLockScreen {
            return OPDUnlockCardPresentation(
                subtitleText: "原生 Aqua 锁屏",
                showsNativeAquaLockToggle: true
            )
        }
        let modeName = defaultMode == "pattern" ? "九宫格手势" : "\(pinLength) 位 PIN"
        return OPDUnlockCardPresentation(
            subtitleText: "已启用 · \(modeName)",
            showsNativeAquaLockToggle: true
        )
    }
}

/// Verified snapshot of the current Aqua CGSession lock state.
/// Distinguishes an explicitly valid session read from a failed/incomplete query (`.unknown`)
/// so a failed `CGSessionCopyCurrentDictionary()` call is NEVER misread as "unlocked".
public enum OPDSessionLockSnapshot: Equatable, Sendable {
    case valid(onConsole: Bool, screenIsLocked: Bool)
    case unknown

    /// Parses a `CGSessionCopyCurrentDictionary()` result into a typed snapshot.
    /// - Returns `.unknown` if `dict` is `nil`, lacks `kCGSSessionOnConsoleKey`, or carries a
    ///   malformed `CGSSessionScreenIsLocked` value.
    /// - Note: macOS omits `CGSSessionScreenIsLocked` when an active Aqua session is unlocked
    ///   and sets it to `true`/`1` while locked, so absence of that key in a valid dictionary
    ///   (with `kCGSSessionOnConsoleKey` present) represents `screenIsLocked: false`.
    public static func fromCGSessionDictionary(_ dict: [String: Any]?) -> OPDSessionLockSnapshot {
        guard let dict else { return .unknown }

        let onConsole: Bool
        if let b = dict["kCGSSessionOnConsoleKey"] as? Bool {
            onConsole = b
        } else if let i = dict["kCGSSessionOnConsoleKey"] as? Int {
            onConsole = (i != 0)
        } else {
            return .unknown
        }

        let screenIsLocked: Bool
        if let rawLocked = dict["CGSSessionScreenIsLocked"] {
            if let b = rawLocked as? Bool {
                screenIsLocked = b
            } else if let i = rawLocked as? Int {
                screenIsLocked = (i != 0)
            } else {
                return .unknown
            }
        } else {
            if let rawLoginDone = dict["kCGSessionLoginDoneKey"] {
                if let b = rawLoginDone as? Bool {
                    if !b { return .unknown }
                } else if let i = rawLoginDone as? Int {
                    if i == 0 { return .unknown }
                } else {
                    return .unknown
                }
            }
            screenIsLocked = false
        }

        return .valid(onConsole: onConsole, screenIsLocked: screenIsLocked)
    }
}

/// Frozen lock-screen strategy for a single lock cycle (lock -> unlock).
public enum OPDLockCycleDecision: String, Equatable, Sendable {
    /// Path 2B: Fast User Switch to LoginWindow for OPDUnlock touch PIN/pattern UI.
    case loginWindowOPDUnlock
    /// Native macOS Aqua LockScreen (`SACLockScreenImmediate()`): keeps desktop session
    /// intact so remote desktop clients are not disconnected.
    case nativeAqua
}

/// Lifecycle phase of the currently active lock cycle.
public enum OPDLockCyclePhase: String, Equatable, Sendable {
    /// Lock API has been initiated by OPDTouchControl and is awaiting OS confirmation
    /// (`com.apple.screenIsLocked` / `CGSSessionScreenIsLocked == true`).
    case pending
    /// Lock transition has been confirmed by the OS.
    case confirmed
}

/// Concrete action returned by the policy state machine.
public enum OPDLockAction: Equatable, Sendable {
    case callSwitchToLoginWindow
    case callLockScreenImmediate
    case noop
}

/// State-machine transition result pairing the action with the allocated `cycleID` (if any).
public struct OPDLockTransition: Equatable, Sendable {
    public let action: OPDLockAction
    public let cycleID: UInt64?

    public init(action: OPDLockAction, cycleID: UInt64? = nil) {
        self.action = action
        self.cycleID = cycleID
    }
}

/// Outcome of reconciling an active `.nativeAqua` cycle against a fresh `OPDSessionLockSnapshot`.
public enum OPDNativeCycleReconcileOutcome: Equatable, Sendable {
    case unchanged
    /// A stale `.confirmed` `.nativeAqua` cycle was cleared because a valid snapshot proved unlocked.
    case clearedStaleConfirmed(cycleID: UInt64)
    /// A `.pending` `.nativeAqua` cycle whose 1.5 s confirmation window previously saw `.unknown`
    /// was rolled back once a valid snapshot proved on-console unlocked.
    case rolledBackTimedOutPending(cycleID: UInt64)
    /// A timed-out `.pending` `.nativeAqua` cycle was promoted to `.confirmed` once a valid
    /// snapshot proved the session is locked (or off-console).
    case confirmedTimedOutPending(cycleID: UInt64)
}

/// A system sleep chosen with the screen on. macOS switches the display off and locks the session itself. The switch to the login window that
/// follows here is reported as "session change at console", macOS takes that for a person, and the sleep ends some 5 s after it began. So the
/// switch waits until the display is back. The session stays locked all the while. Times are `systemUptime`.
public struct OPDSleepSwitchHold: Sendable {
    /// macOS waits up to 30 s for its programs; an announced sleep that was called off before the display went dark holds nothing after this.
    public static let limit: Double = 60
    private var announced: Double?
    private var waiting = false

    public init() {}

    public mutating func willSleep(now: Double) { announced = now }

    /// The session was locked. True: no switch now, `displayIsBack()` will tell.
    public mutating func holds(now: Double) -> Bool {
        guard let since = announced, now - since < Self.limit else { return false }
        waiting = true
        return true
    }

    public mutating func unlocked() { waiting = false }

    /// True: a switch was held back and is due now.
    public mutating func displayIsBack() -> Bool {
        defer { announced = nil; waiting = false }
        return waiting
    }
}

/// Pure lock-screen cycle state machine. Caller must synchronize access (e.g. `NSLock`).
public struct OPDLockScreenCycleState: Sendable {
    /// Frozen decision for the currently active lock cycle, or `nil` when unlocked/idle.
    public private(set) var frozenDecision: OPDLockCycleDecision?
    /// Current lifecycle phase (`pending` vs `confirmed`), or `nil` when unlocked/idle.
    public private(set) var phase: OPDLockCyclePhase?
    /// Monotonic identifier of the active cycle so stale delayed callbacks cannot touch a new cycle.
    public private(set) var activeCycleID: UInt64?
    /// True when the active `.pending` cycle's bounded 1.5 s confirmation check encountered an
    /// `.unknown` CGSession snapshot and is awaiting the next valid snapshot to either roll back
    /// (unlocked) or promote to `.confirmed` (locked/off-console). Strictly scoped to `activeCycleID`.
    public private(set) var pendingConfirmTimedOut: Bool

    private var nextCycleID: UInt64 = 1

    public init() {
        self.frozenDecision = nil
        self.phase = nil
        self.activeCycleID = nil
        self.pendingConfirmTimedOut = false
    }

    private mutating func allocateCycle(
        decision: OPDLockCycleDecision,
        phase: OPDLockCyclePhase
    ) -> UInt64 {
        let id = nextCycleID
        nextCycleID &+= 1
        if nextCycleID == 0 {
            nextCycleID = 1
        }
        frozenDecision = decision
        self.phase = phase
        activeCycleID = id
        pendingConfirmTimedOut = false
        return id
    }

    /// Evaluates the target strategy for a fresh lock cycle.
    /// - When `preferNativeAqua` is `true`, always stays on native Aqua LockScreen even if
    ///   `authdbEnabled` is `true`.
    /// - Default (`preferNativeAqua == false`) preserves existing Path 2B behavior.
    public static func resolveDecision(
        authdbEnabled: Bool,
        preferNativeAqua: Bool
    ) -> OPDLockCycleDecision {
        if preferNativeAqua {
            return .nativeAqua
        }
        return authdbEnabled ? .loginWindowOPDUnlock : .nativeAqua
    }

    /// Reconciles an active `.nativeAqua` cycle against a fresh `OPDSessionLockSnapshot`:
    /// - If `.pending` AND `pendingConfirmTimedOut == true` (1.5 s check saw `.unknown`):
    ///   - `.valid(onConsole: true, screenIsLocked: false)` -> rolls back by exact `activeCycleID`.
    ///   - `.valid(onConsole: _, screenIsLocked: true)` or `.valid(onConsole: false, _)` ->
    ///     promotes `.pending -> .confirmed` and clears `pendingConfirmTimedOut`.
    ///   - `.unknown` -> stays conservative (`.unchanged`).
    /// - If `.confirmed`:
    ///   - `.valid(onConsole: true, screenIsLocked: false)` -> clears stale cycle by `activeCycleID`.
    ///   - All other snapshots (including `.unknown` / locked) -> `.unchanged`.
    /// - Active non-timed-out `.pending` cycles and `.loginWindowOPDUnlock` cycles are never touched.
    @discardableResult
    public mutating func reconcileNativeCycle(
        snapshot: OPDSessionLockSnapshot
    ) -> OPDNativeCycleReconcileOutcome {
        guard case .valid(let onConsole, let screenIsLocked) = snapshot,
              frozenDecision == .nativeAqua,
              let currentID = activeCycleID else {
            return .unchanged
        }

        if phase == .pending && pendingConfirmTimedOut {
            if screenIsLocked || !onConsole {
                phase = .confirmed
                pendingConfirmTimedOut = false
                return .confirmedTimedOutPending(cycleID: currentID)
            }
            _ = rollbackPending(cycleID: currentID)
            return .rolledBackTimedOutPending(cycleID: currentID)
        }

        if phase == .confirmed && onConsole && !screenIsLocked {
            frozenDecision = nil
            phase = nil
            activeCycleID = nil
            pendingConfirmTimedOut = false
            return .clearedStaleConfirmed(cycleID: currentID)
        }

        return .unchanged
    }

    /// Convenience wrapper that clears a stale `.confirmed` `.nativeAqua` cycle when a fresh,
    /// *valid* CGSession snapshot proves on-console unlocked.
    @discardableResult
    public mutating func clearStaleConfirmedNativeCycleIfUnlocked(
        snapshot: OPDSessionLockSnapshot
    ) -> UInt64? {
        guard frozenDecision == .nativeAqua, phase == .confirmed else { return nil }
        if case .clearedStaleConfirmed(let staleID) = reconcileNativeCycle(snapshot: snapshot) {
            return staleID
        }
        return nil
    }

    /// Active lock trigger (`triggerLockScreen`: Power key, Hall lid, UI quick-lock).
    /// - Reconciles any timed-out `.pending` or stale `.confirmed` `.nativeAqua` cycle against
    ///   `snapshot`: valid unlocked clears by `cycleID` and proceeds with the latest policy;
    ///   valid locked promotes timed-out pending to `.confirmed` and returns `.noop`; `.unknown`
    ///   conservatively preserves the cycle and returns `.noop`.
    /// - If `screenIsLocked` is already `true` before passive lock notifications arrive and no
    ///   cycle is frozen yet, delegates to `beginSwitchFromNativeLock` so default Path 2B is
    ///   never swallowed while `preferNativeAqua == true` still stays native.
    public mutating func beginTriggerLockScreen(
        snapshot: OPDSessionLockSnapshot,
        authdbEnabled: Bool,
        preferNativeAqua: Bool
    ) -> OPDLockTransition {
        _ = reconcileNativeCycle(snapshot: snapshot)
        if case .valid(let onConsole, _) = snapshot, !onConsole {
            return OPDLockTransition(action: .noop)
        }
        if frozenDecision != nil {
            return OPDLockTransition(action: .noop)
        }
        if case .valid(true, true) = snapshot {
            return beginSwitchFromNativeLock(
                snapshot: snapshot,
                authdbEnabled: authdbEnabled,
                preferNativeAqua: preferNativeAqua,
                freezeNativeAqua: true
            )
        }
        let decision = Self.resolveDecision(
            authdbEnabled: authdbEnabled,
            preferNativeAqua: preferNativeAqua
        )
        let id = allocateCycle(decision: decision, phase: .pending)
        switch decision {
        case .loginWindowOPDUnlock:
            return OPDLockTransition(action: .callSwitchToLoginWindow, cycleID: id)
        case .nativeAqua:
            return OPDLockTransition(action: .callLockScreenImmediate, cycleID: id)
        }
    }

    /// Passive native-lock observer (`com.apple.screenIsLocked`, `CGSSessionScreenIsLocked`
    /// rising edge) or active `Ctrl+Cmd+Q` intercept (`allowClearStaleConfirmedNative == true`).
    /// - When `allowClearStaleConfirmedNative` is `true` (active `Ctrl+Cmd+Q`), reconciles any
    ///   timed-out `.pending` or stale `.confirmed` `.nativeAqua` cycle against `snapshot`.
    /// - If a cycle is still frozen, promotes `.pending -> .confirmed` on confirmed lock events
    ///   (`freezeNativeAqua == true`, unless `snapshot` explicitly proves the screen is unlocked)
    ///   and strictly returns `.noop` so mid-cycle toggles never re-enter or hijack lock mode.
    public mutating func beginSwitchFromNativeLock(
        snapshot: OPDSessionLockSnapshot,
        authdbEnabled: Bool,
        preferNativeAqua: Bool,
        freezeNativeAqua: Bool = true,
        allowClearStaleConfirmedNative: Bool = false
    ) -> OPDLockTransition {
        if allowClearStaleConfirmedNative {
            _ = reconcileNativeCycle(snapshot: snapshot)
        }
        if case .valid(let onConsole, _) = snapshot, !onConsole {
            return OPDLockTransition(action: .noop)
        }
        if frozenDecision != nil {
            if freezeNativeAqua && phase == .pending {
                if case .valid(true, false) = snapshot {
                    // Do not let a stale delayed lock notification prematurely confirm a fresh
                    // `.pending` cycle while CGSession still reports unlocked.
                } else {
                    phase = .confirmed
                    pendingConfirmTimedOut = false
                }
            }
            return OPDLockTransition(action: .noop)
        }
        let decision = Self.resolveDecision(
            authdbEnabled: authdbEnabled,
            preferNativeAqua: preferNativeAqua
        )
        switch decision {
        case .loginWindowOPDUnlock:
            let id = allocateCycle(decision: .loginWindowOPDUnlock, phase: .pending)
            return OPDLockTransition(action: .callSwitchToLoginWindow, cycleID: id)
        case .nativeAqua:
            if freezeNativeAqua {
                _ = allocateCycle(decision: .nativeAqua, phase: .confirmed)
            }
            return OPDLockTransition(action: .noop)
        }
    }

    /// Rolls back a `.pending` cycle ONLY if `cycleID` still matches `activeCycleID`
    /// (e.g. missing private SAC symbol). Never touches a `.confirmed` or newer cycle.
    @discardableResult
    public mutating func rollbackPending(cycleID: UInt64) -> OPDLockCycleDecision? {
        guard activeCycleID == cycleID, phase == .pending else { return nil }
        let prev = frozenDecision
        frozenDecision = nil
        phase = nil
        activeCycleID = nil
        pendingConfirmTimedOut = false
        return prev
    }

    /// Bounded post-trigger verification for `SACLockScreenImmediate()`:
    /// - If `cycleID` is no longer active or already `.confirmed`, does nothing and returns `nil`.
    /// - If `snapshot == .unknown`, conservatively does NOT roll back, but marks
    ///   `pendingConfirmTimedOut = true` for `cycleID` so the next valid snapshot (from either
    ///   an active lock entry or the 500 ms CG watcher) reconciles it.
    /// - If the OS now reports locked (or off-console), promotes `.pending -> .confirmed` and returns `nil`.
    /// - If explicitly on-console and NOT locked, rolls back the failed lock cycle and returns its decision.
    @discardableResult
    public mutating func confirmOrRollbackPending(
        cycleID: UInt64,
        snapshot: OPDSessionLockSnapshot
    ) -> OPDLockCycleDecision? {
        guard activeCycleID == cycleID, phase == .pending else { return nil }
        guard case .valid(let onConsole, let screenIsLocked) = snapshot else {
            pendingConfirmTimedOut = true
            return nil
        }
        if screenIsLocked || !onConsole {
            phase = .confirmed
            pendingConfirmTimedOut = false
            return nil
        }
        return rollbackPending(cycleID: cycleID)
    }

    /// Clears the per-cycle frozen decision on unlock (`com.apple.screenIsUnlocked`,
    /// `NSWorkspace.sessionDidBecomeActiveNotification`, or CGSSessionScreenIsLocked falling edge).
    /// Pass `onlyDecision: .nativeAqua` for Aqua-only fallback watchers so an in-flight Path 2B
    /// LoginWindow transition is never prematurely cleared.
    @discardableResult
    public mutating func resetCycle(
        onlyDecision: OPDLockCycleDecision? = nil
    ) -> OPDLockCycleDecision? {
        guard let prev = frozenDecision else { return nil }
        if let onlyDecision, prev != onlyDecision {
            return nil
        }
        frozenDecision = nil
        phase = nil
        activeCycleID = nil
        pendingConfirmTimedOut = false
        return prev
    }
}
