// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDLockScreenPolicyCore.swift:
//   1. Default-off preference & UserDefaults toggle round-trip
//   2. CGSession dictionary snapshot parsing (.valid vs .unknown)
//   3. Lock-screen routing matrix (default Path 2B vs opt-in Native Aqua, active & passive)
//   4. Per-cycle freeze, rollback, 1.5 s confirmation timeout & stale cycle reconciliation
//   5. OPDUnlockControlCard UI presentation closure (daemonReachable / authdbEnabled / toggle visibility)
//   6. A sleep chosen with the screen on holds the switch to the login window back until the display is back

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct LockScreenPolicySwiftTest {
    static func main() {
        testPreferenceDefaultAndToggle()
        testSessionSnapshotParsing()
        testDecisionMatrixAndLockRouting()
        testCycleFreezeRollbackAndReconciliation()
        testUnlockCardPresentation()
        testSleepHoldsTheSwitch()

        if failures > 0 {
            fputs("FAILED: lock_screen_policy_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: lock_screen_policy_swift_test (6/6 suites: preference + session-snapshot + lock-routing + cycle-reconcile + card-ui-state + sleep-hold 100% GREEN)")
    }

    private static func testSleepHoldsTheSwitch() {
        var h = OPDSleepSwitchHold()
        check(!h.holds(now: 100), "a lock without a sleep switches at once")
        check(!h.displayIsBack(), "and leaves nothing to do")
        h.willSleep(now: 200)
        check(h.holds(now: 200.1), "macOS locks some 0.1 s after the announcement: no switch then")
        check(h.displayIsBack(), "the switch comes with the display")
        check(!h.displayIsBack(), "once")
        check(!h.holds(now: 201), "the next lock is an ordinary one")
        h.willSleep(now: 300)
        _ = h.holds(now: 300.1)
        h.unlocked()
        check(!h.displayIsBack(), "unlocked meanwhile: nobody is thrown out again")
        h.willSleep(now: 400)
        check(!h.displayIsBack(), "a sleep of an unlocked session")
        h.willSleep(now: 500)
        check(!h.holds(now: 560), "a sleep that was called off does not hold a later lock")
    }

    private static func testPreferenceDefaultAndToggle() {
        check(
            kOPDPreferNativeAquaLockScreenKey == "org.unixnu.opdunlock.preferNativeAquaLockScreen",
            "preference key constant mismatch"
        )

        let suiteName = "org.unixnu.opdunlock.test.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else {
            check(false, "failed to create isolated UserDefaults suite")
            return
        }
        defer { defaults.removePersistentDomain(forName: suiteName) }

        check(!OPDLockScreenPreference.isNativeAquaPreferred(in: defaults),
              "native Aqua lock preference must default to false (Path 2B default)")

        OPDLockScreenPreference.setNativeAquaPreferred(true, in: defaults)
        check(OPDLockScreenPreference.isNativeAquaPreferred(in: defaults),
              "preference toggle on must persist true")

        OPDLockScreenPreference.setNativeAquaPreferred(false, in: defaults)
        check(!OPDLockScreenPreference.isNativeAquaPreferred(in: defaults),
              "preference toggle off must persist false")
    }

    private static func testSessionSnapshotParsing() {
        let unlocked = OPDSessionLockSnapshot.valid(onConsole: true, screenIsLocked: false)
        let locked = OPDSessionLockSnapshot.valid(onConsole: true, screenIsLocked: true)
        let offConsoleUnlocked = OPDSessionLockSnapshot.valid(onConsole: false, screenIsLocked: false)
        let offConsoleLocked = OPDSessionLockSnapshot.valid(onConsole: false, screenIsLocked: true)

        check(OPDSessionLockSnapshot.fromCGSessionDictionary(nil) == .unknown,
              "nil dictionary must parse as .unknown")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary([:]) == .unknown,
              "missing kCGSSessionOnConsoleKey must parse as .unknown")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary(["kCGSSessionOnConsoleKey": "yes"]) == .unknown,
              "malformed kCGSSessionOnConsoleKey must parse as .unknown")

        check(OPDSessionLockSnapshot.fromCGSessionDictionary(["kCGSSessionOnConsoleKey": true]) == unlocked,
              "on-console bool without lock key must parse as unlocked")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary(["kCGSSessionOnConsoleKey": 1]) == unlocked,
              "on-console int=1 without lock key must parse as unlocked")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary(["kCGSSessionOnConsoleKey": false]) == offConsoleUnlocked,
              "off-console bool=false must parse as off-console unlocked")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary(["kCGSSessionOnConsoleKey": 0]) == offConsoleUnlocked,
              "off-console int=0 must parse as off-console unlocked")

        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": true,
            "CGSSessionScreenIsLocked": true,
        ]) == locked, "bool lock=true must parse as locked")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": 1,
            "CGSSessionScreenIsLocked": 1,
        ]) == locked, "int lock=1 must parse as locked")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": true,
            "CGSSessionScreenIsLocked": 0,
        ]) == unlocked, "int lock=0 must parse as unlocked")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": false,
            "CGSSessionScreenIsLocked": true,
        ]) == offConsoleLocked, "off-console with lock=true must preserve both flags")

        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": true,
            "CGSSessionScreenIsLocked": "bad",
        ]) == .unknown, "malformed CGSSessionScreenIsLocked must parse as .unknown")

        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": true,
            "kCGSessionLoginDoneKey": false,
        ]) == .unknown, "kCGSessionLoginDoneKey=false with omitted lock key must parse as .unknown")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": true,
            "kCGSessionLoginDoneKey": 0,
        ]) == .unknown, "kCGSessionLoginDoneKey=0 with omitted lock key must parse as .unknown")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": true,
            "kCGSessionLoginDoneKey": "bad",
        ]) == .unknown, "malformed kCGSessionLoginDoneKey must parse as .unknown")
        check(OPDSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": true,
            "kCGSessionLoginDoneKey": 1,
        ]) == unlocked, "kCGSessionLoginDoneKey=1 with omitted lock key must parse as unlocked")
    }

    private static func testDecisionMatrixAndLockRouting() {
        let unlocked = OPDSessionLockSnapshot.valid(onConsole: true, screenIsLocked: false)
        let locked = OPDSessionLockSnapshot.valid(onConsole: true, screenIsLocked: true)
        let away = OPDSessionLockSnapshot.valid(onConsole: false, screenIsLocked: false)

        // Pure decision matrix
        check(OPDLockScreenCycleState.resolveDecision(authdbEnabled: true, preferNativeAqua: false) == .loginWindowOPDUnlock,
              "authdb=true + preferNative=false -> Path 2B LoginWindow")
        check(OPDLockScreenCycleState.resolveDecision(authdbEnabled: true, preferNativeAqua: true) == .nativeAqua,
              "authdb=true + preferNative=true -> Native Aqua")
        check(OPDLockScreenCycleState.resolveDecision(authdbEnabled: false, preferNativeAqua: false) == .nativeAqua,
              "authdb=false + preferNative=false -> Native Aqua")
        check(OPDLockScreenCycleState.resolveDecision(authdbEnabled: false, preferNativeAqua: true) == .nativeAqua,
              "authdb=false + preferNative=true -> Native Aqua")

        // Active trigger & passive lock routing across all 4 combinations
        for auth in [true, false] {
            for prefer in [true, false] {
                var state = OPDLockScreenCycleState()
                let useLogin = auth && !prefer
                let expectedDecision: OPDLockCycleDecision = useLogin ? .loginWindowOPDUnlock : .nativeAqua

                let first = state.beginTriggerLockScreen(
                    snapshot: unlocked,
                    authdbEnabled: auth,
                    preferNativeAqua: prefer
                )
                check(first.action == (useLogin ? .callSwitchToLoginWindow : .callLockScreenImmediate),
                      "trigger action mismatch for auth=\(auth) prefer=\(prefer)")
                check(first.cycleID != nil && state.phase == .pending && state.frozenDecision == expectedDecision,
                      "trigger must allocate pending cycle with frozen decision")

                // Stale delayed lock notification while snapshot still proves unlocked must NOT prematurely confirm
                let staleEcho = state.beginSwitchFromNativeLock(
                    snapshot: unlocked,
                    authdbEnabled: auth,
                    preferNativeAqua: !prefer
                )
                check(staleEcho.action == .noop && state.phase == .pending && state.activeCycleID == first.cycleID,
                      "unlocked snapshot must not prematurely confirm pending cycle")

                // Confirmed lock notification promotes .pending -> .confirmed and ignores mid-cycle preference flip
                let echo = state.beginSwitchFromNativeLock(
                    snapshot: locked,
                    authdbEnabled: auth,
                    preferNativeAqua: !prefer
                )
                check(echo.action == .noop && state.phase == .confirmed && state.activeCycleID == first.cycleID,
                      "mid-cycle passive lock must confirm without re-entering")
                check(state.frozenDecision == expectedDecision,
                      "mid-cycle preference flip must not alter frozen decision")

                // Second trigger while frozen is strictly a no-op
                let dup = state.beginTriggerLockScreen(
                    snapshot: locked,
                    authdbEnabled: !auth,
                    preferNativeAqua: !prefer
                )
                check(dup.action == .noop && state.activeCycleID == first.cycleID,
                      "duplicate trigger during frozen cycle must be noop")

                // Aqua-only reset only clears .nativeAqua, never Path 2B
                check(state.resetCycle(onlyDecision: .nativeAqua) == (useLogin ? nil : .nativeAqua),
                      "onlyDecision=.nativeAqua mismatch for auth=\(auth) prefer=\(prefer)")
                if useLogin {
                    check(state.frozenDecision == .loginWindowOPDUnlock,
                          "Path 2B cycle must survive Aqua-only reset")
                    check(state.resetCycle() == .loginWindowOPDUnlock,
                          "unconditional reset must clear Path 2B cycle")
                }
                check(state.frozenDecision == nil && state.phase == nil && state.activeCycleID == nil,
                      "cycle state must be clean after reset")

                // Passive lock notification from idle
                let passive = state.beginSwitchFromNativeLock(
                    snapshot: locked,
                    authdbEnabled: auth,
                    preferNativeAqua: prefer
                )
                check(passive.action == (useLogin ? .callSwitchToLoginWindow : .noop),
                      "passive lock action mismatch for auth=\(auth) prefer=\(prefer)")
                if useLogin {
                    check(state.frozenDecision == .loginWindowOPDUnlock && state.phase == .pending,
                          "passive Path 2B lock must allocate pending loginWindow cycle")
                } else {
                    check(state.frozenDecision == .nativeAqua && state.phase == .confirmed,
                          "passive native lock must freeze confirmed nativeAqua cycle")
                }
            }
        }

        // Off-console session never locks or switches
        var awayState = OPDLockScreenCycleState()
        check(awayState.beginTriggerLockScreen(snapshot: away, authdbEnabled: true, preferNativeAqua: false).action == .noop,
              "off-console trigger must be noop")
        check(awayState.beginSwitchFromNativeLock(snapshot: away, authdbEnabled: true, preferNativeAqua: false).action == .noop,
              "off-console passive switch must be noop")
        check(awayState.frozenDecision == nil, "off-console noop must not freeze cycle")

        // Already-locked on-console snapshot in triggerLockScreen delegates to beginSwitchFromNativeLock
        var alreadyLockedPath2B = OPDLockScreenCycleState()
        let sw = alreadyLockedPath2B.beginTriggerLockScreen(snapshot: locked, authdbEnabled: true, preferNativeAqua: false)
        check(sw.action == .callSwitchToLoginWindow && alreadyLockedPath2B.frozenDecision == .loginWindowOPDUnlock,
              "already-locked Path 2B trigger must still switch to LoginWindow")

        var alreadyLockedNative = OPDLockScreenCycleState()
        let stay = alreadyLockedNative.beginTriggerLockScreen(snapshot: locked, authdbEnabled: true, preferNativeAqua: true)
        check(stay.action == .noop && alreadyLockedNative.frozenDecision == .nativeAqua && alreadyLockedNative.phase == .confirmed,
              "already-locked Native Aqua trigger must stay native and freeze confirmed")

        // Active Ctrl+Cmd+Q intercept (freezeNativeAqua: false) does not freeze when staying native
        var shortcutState = OPDLockScreenCycleState()
        let shortcutNative = shortcutState.beginSwitchFromNativeLock(
            snapshot: unlocked,
            authdbEnabled: true,
            preferNativeAqua: true,
            freezeNativeAqua: false,
            allowClearStaleConfirmedNative: true
        )
        check(shortcutNative.action == .noop && shortcutState.frozenDecision == nil,
              "Ctrl+Cmd+Q with preferNative=true must noop without freezing")
    }

    private static func testCycleFreezeRollbackAndReconciliation() {
        let unlocked = OPDSessionLockSnapshot.valid(onConsole: true, screenIsLocked: false)
        let locked = OPDSessionLockSnapshot.valid(onConsole: true, screenIsLocked: true)
        let away = OPDSessionLockSnapshot.valid(onConsole: false, screenIsLocked: false)

        // 1. Timed-out pending native cycle after .unknown -> conservative until valid snapshot arrives
        var state = OPDLockScreenCycleState()
        let first = state.beginTriggerLockScreen(snapshot: unlocked, authdbEnabled: true, preferNativeAqua: true)
        guard let id1 = first.cycleID else {
            check(false, "expected cycleID for first trigger")
            return
        }
        // Non-timed-out pending cycle is untouched by reconcileNativeCycle
        check(state.reconcileNativeCycle(snapshot: unlocked) == .unchanged,
              "non-timed-out pending cycle must not be prematurely reconciled")

        // 1.5 s check sees .unknown -> marks pendingConfirmTimedOut, does NOT roll back
        check(state.confirmOrRollbackPending(cycleID: id1, snapshot: .unknown) == nil,
              ".unknown confirmation must not roll back")
        check(state.pendingConfirmTimedOut && state.phase == .pending,
              ".unknown confirmation must mark pendingConfirmTimedOut")
        check(state.reconcileNativeCycle(snapshot: .unknown) == .unchanged,
              "reconcile with .unknown must remain unchanged")

        // Valid unlocked snapshot rolls back timed-out pending cycle by exact cycleID
        check(state.reconcileNativeCycle(snapshot: unlocked) == .rolledBackTimedOutPending(cycleID: id1),
              "valid unlocked snapshot must roll back timed-out pending cycle")
        check(state.frozenDecision == nil && !state.pendingConfirmTimedOut,
              "rollback must clear state and timeout flag")

        // 2. Timed-out pending native cycle promotes to .confirmed when valid locked/away snapshot arrives
        let second = state.beginTriggerLockScreen(snapshot: unlocked, authdbEnabled: true, preferNativeAqua: true)
        guard let id2 = second.cycleID else {
            check(false, "expected cycleID for second trigger")
            return
        }
        check(id2 != id1, "cycleID must advance monotonically")
        check(state.rollbackPending(cycleID: id1) == nil,
              "stale cycleID must never roll back newer cycle")
        check(state.confirmOrRollbackPending(cycleID: id2, snapshot: .unknown) == nil,
              "second cycle .unknown sets timeout")
        check(state.reconcileNativeCycle(snapshot: locked) == .confirmedTimedOutPending(cycleID: id2),
              "valid locked snapshot must promote timed-out pending to confirmed")
        check(state.phase == .confirmed && !state.pendingConfirmTimedOut,
              "promoted cycle must be confirmed with timeout cleared")
        check(state.rollbackPending(cycleID: id2) == nil,
              "rollbackPending must never roll back a confirmed cycle")

        // 3. Stale confirmed native cycle reconciliation
        check(state.clearStaleConfirmedNativeCycleIfUnlocked(snapshot: .unknown) == nil,
              ".unknown must not clear stale confirmed cycle")
        check(state.clearStaleConfirmedNativeCycleIfUnlocked(snapshot: locked) == nil,
              "locked snapshot must not clear confirmed cycle")
        check(state.clearStaleConfirmedNativeCycleIfUnlocked(snapshot: away) == nil,
              "off-console snapshot must not clear confirmed cycle")
        check(state.clearStaleConfirmedNativeCycleIfUnlocked(snapshot: unlocked) == id2,
              "valid on-console unlocked snapshot must clear stale confirmed native cycle")
        check(state.frozenDecision == nil, "cleared stale confirmed cycle must be idle")

        // 4. confirmOrRollbackPending immediate rollback on unlocked & promotion on away
        let third = state.beginTriggerLockScreen(snapshot: unlocked, authdbEnabled: true, preferNativeAqua: true)
        guard let id3 = third.cycleID else {
            check(false, "expected cycleID for third trigger")
            return
        }
        check(state.confirmOrRollbackPending(cycleID: id3, snapshot: unlocked) == .nativeAqua,
              "unlocked confirmation check must roll back failed native lock")
        check(state.frozenDecision == nil, "failed native lock rollback must clear state")

        let fourth = state.beginTriggerLockScreen(snapshot: unlocked, authdbEnabled: true, preferNativeAqua: true)
        guard let id4 = fourth.cycleID else {
            check(false, "expected cycleID for fourth trigger")
            return
        }
        check(state.confirmOrRollbackPending(cycleID: id4, snapshot: away) == nil && state.phase == .confirmed,
              "off-console confirmation check must promote pending to confirmed")

        // Active Ctrl+Cmd+Q clears stale confirmed native cycle when unlocked and honors updated preference
        let switched = state.beginSwitchFromNativeLock(
            snapshot: unlocked,
            authdbEnabled: true,
            preferNativeAqua: false,
            freezeNativeAqua: false,
            allowClearStaleConfirmedNative: true
        )
        check(switched.action == .callSwitchToLoginWindow && state.frozenDecision == .loginWindowOPDUnlock,
              "active shortcut must clear stale confirmed native cycle and honor Path 2B")

        // Path 2B cycle is never reconciled by reconcileNativeCycle
        check(state.reconcileNativeCycle(snapshot: unlocked) == .unchanged,
              "reconcileNativeCycle must never touch loginWindowOPDUnlock cycles")
        check(state.resetCycle() == .loginWindowOPDUnlock && state.resetCycle() == nil,
              "resetCycle clears once then returns nil when idle")
    }

    private static func testUnlockCardPresentation() {
        // 1. daemonReachable == false: NEVER display "原生 Aqua 锁屏" and ALWAYS hide toggle
        for authdb in [false, true] {
            for preferNative in [false, true] {
                let p = OPDUnlockCardPresentation.resolve(
                    daemonReachable: false,
                    authdbEnabled: authdb,
                    pinEnabled: true,
                    patternEnabled: true,
                    defaultMode: "pin",
                    pinLength: 4,
                    preferNativeAquaLockScreen: preferNative
                )
                check(p.subtitleText == "后台服务未连接",
                      "offline daemon must show offline subtitle (authdb=\(authdb), preferNative=\(preferNative)), got '\(p.subtitleText)'")
                check(!p.showsNativeAquaLockToggle,
                      "offline daemon must hide native Aqua toggle (authdb=\(authdb), preferNative=\(preferNative))")
            }
        }

        // 2. daemonReachable == true && authdbEnabled == false:
        //    system is already using native lock screen -> never show "原生 Aqua 锁屏", hide no-op toggle
        for preferNative in [false, true] {
            let unconfigured = OPDUnlockCardPresentation.resolve(
                daemonReachable: true,
                authdbEnabled: false,
                pinEnabled: false,
                patternEnabled: false,
                defaultMode: "pin",
                pinLength: 4,
                preferNativeAquaLockScreen: preferNative
            )
            check(unconfigured.subtitleText == "未配置",
                  "unconfigured authdb=false must show '未配置' (preferNative=\(preferNative)), got '\(unconfigured.subtitleText)'")
            check(!unconfigured.showsNativeAquaLockToggle,
                  "authdb=false unconfigured must hide native Aqua toggle")

            let configuredPin = OPDUnlockCardPresentation.resolve(
                daemonReachable: true,
                authdbEnabled: false,
                pinEnabled: true,
                patternEnabled: false,
                defaultMode: "pin",
                pinLength: 6,
                preferNativeAquaLockScreen: preferNative
            )
            check(configuredPin.subtitleText == "已配置 · 未启用",
                  "configured pin authdb=false must show '已配置 · 未启用' (preferNative=\(preferNative)), got '\(configuredPin.subtitleText)'")
            check(!configuredPin.showsNativeAquaLockToggle,
                  "authdb=false configured pin must hide native Aqua toggle")

            let configuredPattern = OPDUnlockCardPresentation.resolve(
                daemonReachable: true,
                authdbEnabled: false,
                pinEnabled: false,
                patternEnabled: true,
                defaultMode: "pattern",
                pinLength: 4,
                preferNativeAquaLockScreen: preferNative
            )
            check(configuredPattern.subtitleText == "已配置 · 未启用",
                  "configured pattern authdb=false must show '已配置 · 未启用' (preferNative=\(preferNative)), got '\(configuredPattern.subtitleText)'")
            check(!configuredPattern.showsNativeAquaLockToggle,
                  "authdb=false configured pattern must hide native Aqua toggle")
        }

        // 3. daemonReachable == true && authdbEnabled == true: toggle is visible and subtitle reflects mode
        let enabledPin4 = OPDUnlockCardPresentation.resolve(
            daemonReachable: true,
            authdbEnabled: true,
            pinEnabled: true,
            patternEnabled: false,
            defaultMode: "pin",
            pinLength: 4,
            preferNativeAquaLockScreen: false
        )
        check(enabledPin4.subtitleText == "已启用 · 4 位 PIN" && enabledPin4.showsNativeAquaLockToggle,
              "enabled 4-digit PIN presentation mismatch: \(enabledPin4)")

        let enabledPin6 = OPDUnlockCardPresentation.resolve(
            daemonReachable: true,
            authdbEnabled: true,
            pinEnabled: true,
            patternEnabled: false,
            defaultMode: "pin",
            pinLength: 6,
            preferNativeAquaLockScreen: false
        )
        check(enabledPin6.subtitleText == "已启用 · 6 位 PIN" && enabledPin6.showsNativeAquaLockToggle,
              "enabled 6-digit PIN presentation mismatch: \(enabledPin6)")

        let enabledPattern = OPDUnlockCardPresentation.resolve(
            daemonReachable: true,
            authdbEnabled: true,
            pinEnabled: false,
            patternEnabled: true,
            defaultMode: "pattern",
            pinLength: 4,
            preferNativeAquaLockScreen: false
        )
        check(enabledPattern.subtitleText == "已启用 · 九宫格手势" && enabledPattern.showsNativeAquaLockToggle,
              "enabled pattern presentation mismatch: \(enabledPattern)")

        let enabledNativeAqua = OPDUnlockCardPresentation.resolve(
            daemonReachable: true,
            authdbEnabled: true,
            pinEnabled: true,
            patternEnabled: true,
            defaultMode: "pattern",
            pinLength: 4,
            preferNativeAquaLockScreen: true
        )
        check(enabledNativeAqua.subtitleText == "原生 Aqua 锁屏" && enabledNativeAqua.showsNativeAquaLockToggle,
              "enabled native Aqua opt-in presentation mismatch: \(enabledNativeAqua)")
    }
}
