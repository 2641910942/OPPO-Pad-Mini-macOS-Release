// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDUnlockSettingsView — Integrated "触控解锁" Liquid Glass settings module inside OPDTouchControl.app.
// Talks directly to root LaunchDaemon opd-unlockd over /var/run/org.unixnu.opdunlock.sock
// (zero sudo popups, zero plaintext storage, zero extra menu bar icons, 100% native SF Symbols).

import AppKit
import Combine
import Darwin
import Foundation
import SwiftUI
import UniformTypeIdentifiers

private let kUnlockBlue = Color(red: 0.04, green: 0.52, blue: 1.0)
private let kUnlockGlassTint = Color.black.opacity(0.18)

// MARK: - Unix Domain Socket Client to opd-unlockd + Path 2B Lock Trigger

final class OPDUnlockDaemonClient {
    static let sockPath = "/var/run/org.unixnu.opdunlock.sock"

    static func send(_ payload: [String: Any], timeoutSec: Int = 4) -> [String: Any]? {
        guard let jsonData = try? JSONSerialization.data(withJSONObject: payload),
              var jsonStr = String(data: jsonData, encoding: .utf8) else {
            return nil
        }
        jsonStr.append("\n")

        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        if fd < 0 { return nil }
        defer { Darwin.close(fd) }

        var one: Int32 = 1
        Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: max(1, timeoutSec), tv_usec: 0)
        Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = sockPath.utf8CString
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        if pathBytes.count > maxLen { return nil }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
            }
        }

        let connectRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if connectRc != 0 { return nil }

        let sendBytes = Array(jsonStr.utf8)
        var off = 0
        while off < sendBytes.count {
            let w = sendBytes.withUnsafeBytes { raw in
                Darwin.write(fd, raw.baseAddress!.advanced(by: off), sendBytes.count - off)
            }
            if w <= 0 { return nil }
            off += w
        }

        var respData = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            respData.append(buf, count: n)
            if buf[0..<n].contains(UInt8(ascii: "\n")) || respData.count > 16384 { break }
        }
        guard !respData.isEmpty,
              let obj = try? JSONSerialization.jsonObject(with: respData) as? [String: Any] else {
            return nil
        }
        if let enabled = obj["authdbEnabled"] as? Bool {
            setCachedAuthDBEnabled(enabled)
        }
        return obj
    }

    static let preferNativeAquaLockScreenKey = kOPDPreferNativeAquaLockScreenKey

    /// User-explicit opt-in (default `false`): keep lock screen in the Aqua desktop session
    /// (`SACLockScreenImmediate()`) instead of Path 2B (`SACSwitchToLoginWindow()`) so remote
    /// desktop clients are not disconnected across lock/unlock.
    static var preferNativeAquaLockScreen: Bool {
        get { OPDLockScreenPreference.isNativeAquaPreferred() }
        set { OPDLockScreenPreference.setNativeAquaPreferred(newValue) }
    }

    private static let hotCurtainDefaultsKey = "OPDPreferHotCurtainLock"

    /// Plan B Hybrid Dual-Track: when enabled (default true), daily short-press power/cover
    /// locks mount the 120Hz GPU Curtain Lock while keeping Aqua desktop alive (0ms unlock,
    /// zero SecurityAgentHelper / audiomxd spin). Cold boot & manual hard lock still use Path 2B.
    static var preferHotCurtainLock: Bool {
        get {
            if UserDefaults.standard.object(forKey: hotCurtainDefaultsKey) == nil {
                return true
            }
            return UserDefaults.standard.bool(forKey: hotCurtainDefaultsKey)
        }
        set {
            UserDefaults.standard.set(newValue, forKey: hotCurtainDefaultsKey)
        }
    }

    private static let cacheLock = NSLock()
    private static var cachedAuthDBEnabled: Bool?
    /// Per-lock-cycle frozen decision state machine so a lock cycle can NEVER re-enter
    /// `SACSwitchToLoginWindow()` or switch lock strategies mid-cycle if preferences change
    /// before unlock. Cleared on unlock notifications, CG watcher falling edge, or verified
    /// live CGSession unlocked reconciliation before active lock triggers.
    private static var lockCycleState = OPDLockScreenCycleState()
    /// Active delayed confirmation timer for a `.pending` native Aqua lock (protected by `cacheLock`).
    private static var pendingConfirmWork: DispatchWorkItem?
    private static var pendingConfirmCycleID: UInt64?

    typealias SACVoidFn = @convention(c) () -> Void
    private static let loginFrameworkHandle: UnsafeMutableRawPointer? =
        dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY)
    private static let sacSwitchToLoginWindowFn: SACVoidFn? = {
        guard let h = loginFrameworkHandle, let ptr = dlsym(h, "SACSwitchToLoginWindow") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()
    private static let sacLockScreenImmediateFn: SACVoidFn? = {
        guard let h = loginFrameworkHandle, let ptr = dlsym(h, "SACLockScreenImmediate") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()

    private static func currentSessionLockSnapshot() -> OPDSessionLockSnapshot {
        let dict = CGSessionCopyCurrentDictionary() as? [String: Any]
        return OPDSessionLockSnapshot.fromCGSessionDictionary(dict)
    }

    private static func cancelPendingConfirmWorkLocked(matchingCycleID: UInt64? = nil) {
        if let matchingCycleID, pendingConfirmCycleID != matchingCycleID {
            return
        }
        pendingConfirmWork?.cancel()
        pendingConfirmWork = nil
        pendingConfirmCycleID = nil
    }

    static func setCachedAuthDBEnabled(_ enabled: Bool) {
        cacheLock.lock()
        cachedAuthDBEnabled = enabled
        cacheLock.unlock()
    }

    static func getCachedAuthDBEnabled() -> Bool? {
        cacheLock.lock()
        let v = cachedAuthDBEnabled
        cacheLock.unlock()
        return v
    }

    private static let nativeLockConfirmDelaySec: TimeInterval = 1.5

    static func resetLockSwitchLatch(
        source: String = "unlock",
        onlyDecision: OPDLockCycleDecision? = nil
    ) {
        cacheLock.lock()
        let prev = lockCycleState.resetCycle(onlyDecision: onlyDecision)
        if prev != nil {
            cancelPendingConfirmWorkLocked()
        }
        cacheLock.unlock()
        if let prev {
            print(String(format: "[%.3f] [kbd-lock] resetLockSwitchLatch src=%@ prev=%@",
                         CACurrentMediaTime(), source, prev.rawValue))
            fflush(stdout)
        }
    }

    /// Reconciles an active `.nativeAqua` cycle against a fresh `OPDSessionLockSnapshot`:
    /// - Timed-out `.pending` (whose 1.5 s confirmation check encountered `.unknown`):
    ///   rolls back on valid unlocked, promotes to `.confirmed` on valid locked/off-console.
    /// - Stale `.confirmed` (fast unlock between 500 ms polls + missed unlock notification):
    ///   clears on valid on-console unlocked.
    /// - Strictly no-op on `.unknown`.
    @discardableResult
    static func reconcileNativeLockCycle(
        snapshot: OPDSessionLockSnapshot,
        source: String
    ) -> OPDNativeCycleReconcileOutcome {
        cacheLock.lock()
        let outcome = lockCycleState.reconcileNativeCycle(snapshot: snapshot)
        switch outcome {
        case .clearedStaleConfirmed(let cycleID),
             .rolledBackTimedOutPending(let cycleID),
             .confirmedTimedOutPending(let cycleID):
            cancelPendingConfirmWorkLocked(matchingCycleID: cycleID)
        case .unchanged:
            break
        }
        cacheLock.unlock()

        switch outcome {
        case .clearedStaleConfirmed(let cycleID):
            print(String(format: "[%.3f] [kbd-lock] clearStaleConfirmedNative src=%@ cycle=%llu",
                         CACurrentMediaTime(), source, cycleID))
            fflush(stdout)
        case .rolledBackTimedOutPending(let cycleID):
            print(String(format: "[%.3f] [kbd-lock] rollbackTimedOutPendingNative src=%@ cycle=%llu",
                         CACurrentMediaTime(), source, cycleID))
            fflush(stdout)
        case .confirmedTimedOutPending(let cycleID):
            print(String(format: "[%.3f] [kbd-lock] confirmTimedOutPendingNative src=%@ cycle=%llu",
                         CACurrentMediaTime(), source, cycleID))
            fflush(stdout)
        case .unchanged:
            break
        }
        return outcome
    }

    private static func rollbackPendingLockCycle(cycleID: UInt64, reason: String) {
        cacheLock.lock()
        let rolled = lockCycleState.rollbackPending(cycleID: cycleID)
        cancelPendingConfirmWorkLocked(matchingCycleID: cycleID)
        cacheLock.unlock()
        if let rolled {
            print(String(format: "[%.3f] [kbd-lock] rollbackPending cycle=%llu prev=%@ reason=%@",
                         CACurrentMediaTime(), cycleID, rolled.rawValue, reason))
            fflush(stdout)
        }
    }

    private static func schedulePendingNativeLockConfirmation(cycleID: UInt64) {
        let work = DispatchWorkItem {
            let snapshot = currentSessionLockSnapshot()
            cacheLock.lock()
            let rolled = lockCycleState.confirmOrRollbackPending(
                cycleID: cycleID,
                snapshot: snapshot
            )
            if pendingConfirmCycleID == cycleID {
                pendingConfirmWork = nil
                pendingConfirmCycleID = nil
            }
            cacheLock.unlock()
            if let rolled {
                let lockedFlag: Int
                let onConsoleFlag: Int
                if case .valid(let onConsole, let locked) = snapshot {
                    onConsoleFlag = onConsole ? 1 : 0
                    lockedFlag = locked ? 1 : 0
                } else {
                    onConsoleFlag = -1
                    lockedFlag = -1
                }
                print(String(format: "[%.3f] [kbd-lock] confirmTimeoutRollback cycle=%llu prev=%@ onConsole=%d locked=%d",
                             CACurrentMediaTime(), cycleID, rolled.rawValue, onConsoleFlag, lockedFlag))
                fflush(stdout)
            }
        }
        cacheLock.lock()
        cancelPendingConfirmWorkLocked()
        pendingConfirmWork = work
        pendingConfirmCycleID = cycleID
        cacheLock.unlock()
        DispatchQueue.global(qos: .utility).asyncAfter(
            deadline: .now() + nativeLockConfirmDelaySec,
            execute: work
        )
    }

    /// Warms `authdbEnabled` cache and `login.framework` symbols off the main thread so
    /// subsequent `com.apple.screenIsLocked` / Power-key lock triggers incur 0 ms I/O.
    static func primeCacheAsync() {
        _ = sacSwitchToLoginWindowFn
        _ = sacLockScreenImmediateFn
        if #available(macOS 26.0, *) {
            Task { @MainActor in
                OPDCurtainLockController.shared.startObservingHardwareScreenState()
            }
        }
        OPDObserveIdleLock {
            // The daemon binds the one-shot claim to this executable, UID and
            // audit session. Never do socket I/O on the main dispatch queue.
            if getCachedAuthDBEnabled() == nil { _ = send(["cmd": "status"]) }
            guard getCachedAuthDBEnabled() != nil,
                  let intent = send(["cmd": "claim_idle_lock"]),
                  intent["ok"] as? Bool == true else { return }
            DispatchQueue.main.async {
                guard OPDIdleLockIsCurrent(intent) else { return }
                triggerLockScreen()
            }
        }
        DispatchQueue.global(qos: .utility).async {
            _ = send(["cmd": "status"])
        }
    }

    // Invoked by Power key (kGestKeyLockScreen), Hall lid, or "立即锁屏" button:
    //   - If user opted into Native Aqua LockScreen -> stock SACLockScreenImmediate() (even if AuthDB is enabled)
    //   - Else if OPDUnlock AuthDB is active -> Path 2B SACSwitchToLoginWindow() (zero double-lock!)
    //   - Otherwise -> stock SACLockScreenImmediate()
    // Decision is frozen per lock cycle until unlock to prevent mid-cycle re-entry or hijacking,
    // with automatic rollback on missing/failed SAC calls and live CGSession reconciliation for
    // stale confirmed native cycles after missed unlock notifications.
    static func triggerLockScreen(forceHardLock: Bool = false) {
        let snapshot = currentSessionLockSnapshot()
        // Reconcile timed-out `.pending` or stale `.confirmed` `.nativeAqua` cycles before
        // checking off-console or daemon cache, so locked/off-console snapshots promote timed-out
        // pending to `.confirmed` and unlocked snapshots clear stale state before fresh policy lookup.
        _ = reconcileNativeLockCycle(snapshot: snapshot, source: "triggerLockScreen")
        // Guard: NEVER lock/switch if session is explicitly off-console (prevents stacked loginwindows)
        if case .valid(false, _) = snapshot { return }

        let preferNative = preferNativeAquaLockScreen
        let needDaemonQuery: Bool = {
            if preferNative { return false }
            cacheLock.lock()
            defer { cacheLock.unlock() }
            return lockCycleState.frozenDecision == nil && cachedAuthDBEnabled == nil
        }()
        if needDaemonQuery {
            _ = send(["cmd": "status"])
        }

        // Plan B Hybrid Dual-Track: daily lock uses 120Hz GPU Hot Curtain (zero UID 0 hard switch)
        // when OPDUnlock is active, unless user explicitly requested Native Aqua or Hard Lock.
        if #available(macOS 26.0, *), !forceHardLock, !preferNative, preferHotCurtainLock {
            let authdbNow: Bool = {
                cacheLock.lock()
                defer { cacheLock.unlock() }
                return cachedAuthDBEnabled ?? false
            }()
            if authdbNow {
                OPDKeySoundAudioCore.suspendAllSync(timeout: 0.3)
                var lockedOnCurtain = false
                if Thread.isMainThread {
                    lockedOnCurtain = MainActor.assumeIsolated {
                        OPDCurtainLockController.shared.lockNow(reason: "power_or_idle")
                    }
                } else {
                    DispatchQueue.main.sync {
                        lockedOnCurtain = MainActor.assumeIsolated {
                            OPDCurtainLockController.shared.lockNow(reason: "power_or_idle")
                        }
                    }
                }
                if lockedOnCurtain {
                    print(String(format: "[%.3f] [kbd-lock] triggerLockScreen action=hotCurtain120Hz authdb=1",
                                 CACurrentMediaTime()))
                    fflush(stdout)
                    return
                }
            }
        }

        let authdbEnabled: Bool
        let transition: OPDLockTransition
        do {
            cacheLock.lock()
            defer { cacheLock.unlock() }
            authdbEnabled = cachedAuthDBEnabled ?? false
            transition = lockCycleState.beginTriggerLockScreen(
                snapshot: snapshot,
                authdbEnabled: authdbEnabled,
                preferNativeAqua: preferNative
            )
            if transition.action != .noop {
                cancelPendingConfirmWorkLocked()
            }
        }

        switch transition.action {
        case .callSwitchToLoginWindow:
            guard let switchFn = sacSwitchToLoginWindowFn else {
                if let cycleID = transition.cycleID {
                    rollbackPendingLockCycle(cycleID: cycleID, reason: "missing_SACSwitchToLoginWindow")
                }
                return
            }
            OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
            print(String(format: "[%.3f] [kbd-lock] triggerLockScreen action=switchToLoginWindow cycle=%llu preferNative=0 authdb=%d",
                         CACurrentMediaTime(), transition.cycleID ?? 0, authdbEnabled ? 1 : 0))
            fflush(stdout)
            switchFn()
        case .callLockScreenImmediate:
            guard let lockFn = sacLockScreenImmediateFn else {
                if let cycleID = transition.cycleID {
                    rollbackPendingLockCycle(cycleID: cycleID, reason: "missing_SACLockScreenImmediate")
                }
                return
            }
            OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
            print(String(format: "[%.3f] [kbd-lock] triggerLockScreen action=lockScreenImmediate cycle=%llu preferNative=%d authdb=%d",
                         CACurrentMediaTime(), transition.cycleID ?? 0, preferNative ? 1 : 0, authdbEnabled ? 1 : 0))
            fflush(stdout)
            lockFn()
            if let cycleID = transition.cycleID {
                schedulePendingNativeLockConfirmation(cycleID: cycleID)
            }
        case .noop:
            return
        }
    }

    // Invoked on `com.apple.screenIsLocked` (`.deliverImmediately`), `Ctrl+Cmd+Q`, or
    // `CGSSessionScreenIsLocked` rising edge:
    //   - If user opted into Native Aqua LockScreen -> freeze `.nativeAqua` and NEVER hijack
    //     to `SACSwitchToLoginWindow()`.
    //   - Otherwise (default), if AuthDB is enabled -> strictly latched ONCE per lock cycle
    //     to switch into LoginWindow without SecurityAgent respawn storms.
    static func switchToLoginWindowIfAuthDBEnabled(source: String = "unknown") {
        let snapshot = currentSessionLockSnapshot()
        let isActiveShortcut = (source == "ctrl_cmd_q")
        if isActiveShortcut {
            _ = reconcileNativeLockCycle(snapshot: snapshot, source: source)
        }
        if case .valid(false, _) = snapshot { return }

        let preferNative = preferNativeAquaLockScreen
        let wasCached: Bool
        let needDaemonQuery: Bool
        do {
            cacheLock.lock()
            defer { cacheLock.unlock() }
            wasCached = (cachedAuthDBEnabled != nil)
            needDaemonQuery = !preferNative && lockCycleState.frozenDecision == nil && cachedAuthDBEnabled == nil
        }
        if needDaemonQuery {
            _ = send(["cmd": "status"])
        }

        let freezeNative = !isActiveShortcut
        let prevFrozen: OPDLockCycleDecision?
        let transition: OPDLockTransition
        let newFrozen: OPDLockCycleDecision?
        do {
            cacheLock.lock()
            defer { cacheLock.unlock() }
            prevFrozen = lockCycleState.frozenDecision
            let prevPhase = lockCycleState.phase
            let enabled = cachedAuthDBEnabled ?? false
            transition = lockCycleState.beginSwitchFromNativeLock(
                snapshot: snapshot,
                authdbEnabled: enabled,
                preferNativeAqua: preferNative,
                freezeNativeAqua: freezeNative,
                allowClearStaleConfirmedNative: isActiveShortcut
            )
            newFrozen = lockCycleState.frozenDecision
            if (prevPhase == .pending && lockCycleState.phase == .confirmed) || transition.action != .noop {
                cancelPendingConfirmWorkLocked()
            }
        }

        switch transition.action {
        case .callSwitchToLoginWindow:
            guard let switchFn = sacSwitchToLoginWindowFn else {
                if let cycleID = transition.cycleID {
                    rollbackPendingLockCycle(cycleID: cycleID, reason: "missing_SACSwitchToLoginWindow")
                }
                return
            }
            OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
            let now = CACurrentMediaTime()
            let wallMs = Int64(Date().timeIntervalSince1970 * 1000.0)
            print(String(format: "[%.3f] [kbd-lock] switchToLoginWindow src=%@ cycle=%llu wall_ms=%lld cached=%d",
                         now, source, transition.cycleID ?? 0, wallMs, wasCached ? 1 : 0))
            fflush(stdout)
            switchFn()
        case .callLockScreenImmediate:
            return
        case .noop:
            if preferNative && prevFrozen == nil && newFrozen == .nativeAqua {
                print(String(format: "[%.3f] [kbd-lock] stayNativeAquaLock src=%@ preferNative=1",
                             CACurrentMediaTime(), source))
                fflush(stdout)
            }
            return
        }
    }
}

// MARK: - Observable Store for Unlock Settings

@MainActor
final class OPDUnlockSettingsStore: ObservableObject {
    @Published var daemonReachable: Bool = false
    @Published var authdbEnabled: Bool = false
    @Published var autoLoginEnabled: Bool = false
    @Published var username: String = NSUserName()
    @Published var pinEnabled: Bool = false
    @Published var pinLength: Int = 4
    @Published var patternEnabled: Bool = false
    @Published var defaultMode: String = "pin"     // "pin" | "pattern"
    @Published var handedness: String = "center"   // "left" | "center" | "right"
    @Published var hidePattern: Bool = false
    @Published var failCount: Int = 0
    @Published var cooldownRemaining: Int = 0
    @Published var forceNativePassword: Bool = false
    @Published var faceEnrolled: Bool = false
    @Published var faceEnabled: Bool = false
    @Published var faceRequireLiveness: Bool = true
    @Published var faceTemplateCount: Int = 0
    @Published var faceRamArmed: Bool = false
    @Published var faceWorkerReady: Bool = false
    @Published var faceModelsReady: Bool = false
    @Published var faceAssetsReady: Bool = false
    @Published var faceModelsBusy: Bool = false
    @Published var faceModelsCanCancel: Bool = false
    @Published var faceModelsProgress: Double = 0
    @Published var faceModelsStatusText: String = ""
    @Published var faceModelsError: String = ""
    @Published var preferNativeAquaLockScreen: Bool = OPDUnlockDaemonClient.preferNativeAquaLockScreen
    @Published var preferHotCurtainLock: Bool = OPDUnlockDaemonClient.preferHotCurtainLock
    @Published var feedbackText: String = ""
    @Published var feedbackIsError: Bool = false
    @Published var busy: Bool = false

    func setPreferNativeAquaLockScreen(_ enabled: Bool) {
        OPDUnlockDaemonClient.preferNativeAquaLockScreen = enabled
        if preferNativeAquaLockScreen != enabled {
            preferNativeAquaLockScreen = enabled
        }
    }

    func setPreferHotCurtainLock(_ enabled: Bool) {
        OPDUnlockDaemonClient.preferHotCurtainLock = enabled
        if preferHotCurtainLock != enabled {
            preferHotCurtainLock = enabled
        }
    }

    func refresh() {
        let latestPreferNative = OPDUnlockDaemonClient.preferNativeAquaLockScreen
        if preferNativeAquaLockScreen != latestPreferNative {
            preferNativeAquaLockScreen = latestPreferNative
        }
        let latestCurtain = OPDUnlockDaemonClient.preferHotCurtainLock
        if preferHotCurtainLock != latestCurtain {
            preferHotCurtainLock = latestCurtain
        }
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "status"])
            await MainActor.run {
                self.apply(resp)
            }
        }
    }

    private func apply(_ resp: [String: Any]?) {
        guard let resp, (resp["ok"] as? Bool) == true else {
            daemonReachable = false
            return
        }
        daemonReachable = true
        authdbEnabled = (resp["authdbEnabled"] as? Bool) ?? false
        autoLoginEnabled = (resp["autoLoginEnabled"] as? Bool) ?? false
        if let u = resp["username"] as? String, !u.isEmpty { username = u }
        pinEnabled = (resp["pinEnabled"] as? Bool) ?? false
        pinLength = (resp["pinLength"] as? Int) ?? 4
        patternEnabled = (resp["patternEnabled"] as? Bool) ?? false
        defaultMode = (resp["defaultMode"] as? String) ?? "pin"
        handedness = (resp["handedness"] as? String) ?? "center"
        hidePattern = (resp["hidePattern"] as? Bool) ?? false
        failCount = (resp["failCount"] as? Int) ?? 0
        cooldownRemaining = (resp["cooldownRemaining"] as? Int) ?? 0
        forceNativePassword = (resp["forceNativePassword"] as? Bool) ?? false
        faceEnrolled = (resp["faceEnrolled"] as? Bool) ?? false
        faceEnabled = (resp["faceEnabled"] as? Bool) ?? false
        faceRequireLiveness = (resp["faceRequireLiveness"] as? Bool) ?? true
        faceTemplateCount = (resp["faceTemplateCount"] as? Int) ?? 0
        faceRamArmed = (resp["faceRamArmed"] as? Bool) ?? false
        let assetsReady = (resp["faceAssetsReady"] as? Bool) ?? false
        faceAssetsReady = assetsReady
        faceWorkerReady = (resp["faceWorkerReady"] as? Bool) ?? assetsReady
        faceModelsReady = (resp["faceModelsReady"] as? Bool) ?? assetsReady
    }

    private var activeModelDownloadTask: URLSessionDownloadTask?
    private var activeModelSession: URLSession?
    private var activeModelDownloadDelegate: FaceModelDownloadDelegate?
    private var faceModelOpGen: UInt64 = 0

    private final class FaceModelDownloadDelegate: NSObject, URLSessionDownloadDelegate, @unchecked Sendable {
        let onProgress: @Sendable (Double) -> Void
        let onComplete: @Sendable (Result<URL, Error>) -> Void
        private let stateLock = NSLock()
        private var finished = false

        init(onProgress: @escaping @Sendable (Double) -> Void,
             onComplete: @escaping @Sendable (Result<URL, Error>) -> Void) {
            self.onProgress = onProgress
            self.onComplete = onComplete
        }

        func urlSession(_ session: URLSession,
                        downloadTask: URLSessionDownloadTask,
                        didWriteData bytesWritten: Int64,
                        totalBytesWritten: Int64,
                        totalBytesExpectedToWrite: Int64) {
            if UInt64(max(0, totalBytesWritten)) > OPDFaceModelManifest.maxArchiveBytes {
                downloadTask.cancel()
                finish(.failure(NSError(domain: "OPDFaceModels", code: 413,
                                        userInfo: [NSLocalizedDescriptionKey: "archive_too_large"])))
                return
            }
            if totalBytesExpectedToWrite > 0 {
                let frac = min(max(Double(totalBytesWritten) / Double(totalBytesExpectedToWrite), 0.0), 1.0)
                onProgress(frac)
            }
        }

        func urlSession(_ session: URLSession,
                        downloadTask: URLSessionDownloadTask,
                        didFinishDownloadingTo location: URL) {
            if let http = downloadTask.response as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
                finish(.failure(NSError(domain: "OPDFaceModels", code: http.statusCode,
                                        userInfo: [NSLocalizedDescriptionKey: "HTTP \(http.statusCode)"])))
                return
            }
            let tmpCopy = FileManager.default.temporaryDirectory
                .appendingPathComponent("opd-face-dl-\(UUID().uuidString).tar.gz")
            do {
                try FileManager.default.moveItem(at: location, to: tmpCopy)
                finish(.success(tmpCopy))
            } catch {
                finish(.failure(error))
            }
        }

        func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
            if let error {
                finish(.failure(error))
            }
        }

        private func finish(_ result: Result<URL, Error>) {
            stateLock.lock()
            let alreadyDone = finished
            finished = true
            stateLock.unlock()
            guard !alreadyDone else { return }
            onComplete(result)
        }
    }

    func cancelFaceModelDownload() {
        guard faceModelsCanCancel else { return }
        faceModelOpGen &+= 1
        activeModelDownloadTask?.cancel()
        activeModelDownloadTask = nil
        activeModelSession?.invalidateAndCancel()
        activeModelSession = nil
        activeModelDownloadDelegate = nil
        faceModelsBusy = false
        faceModelsCanCancel = false
        faceModelsProgress = 0
        faceModelsStatusText = ""
    }

    func downloadAndInstallFaceModels() {
        guard !faceModelsBusy else { return }
        guard let url = OPDFaceModelManifest.downloadURLs.first else { return }
        faceModelOpGen &+= 1
        let myGen = faceModelOpGen
        faceModelsBusy = true
        faceModelsCanCancel = true
        faceModelsProgress = 0
        faceModelsError = ""
        faceModelsStatusText = OPDL10n.s(en: "Downloading open-source face models…", zh: "正在下载开源面容模型…")

        let delegate = FaceModelDownloadDelegate(
            onProgress: { [weak self] frac in
                Task { @MainActor [weak self] in
                    guard let self, self.faceModelOpGen == myGen, self.faceModelsBusy else { return }
                    self.faceModelsProgress = frac
                    let pct = Int((frac * 100.0).rounded())
                    self.faceModelsStatusText = OPDL10n.s(
                        en: "Downloading face models (\(pct)%)…",
                        zh: "正在下载面容模型（\(pct)%）…"
                    )
                }
            },
            onComplete: { [weak self] result in
                Task { @MainActor [weak self] in
                    guard let self else {
                        if case .success(let archiveURL) = result {
                            try? FileManager.default.removeItem(at: archiveURL)
                        }
                        return
                    }
                    guard self.faceModelOpGen == myGen else {
                        if case .success(let archiveURL) = result {
                            try? FileManager.default.removeItem(at: archiveURL)
                        }
                        return
                    }
                    self.activeModelDownloadTask = nil
                    self.activeModelSession?.finishTasksAndInvalidate()
                    self.activeModelSession = nil
                    self.activeModelDownloadDelegate = nil
                    self.faceModelsCanCancel = false
                    switch result {
                    case .success(let archiveURL):
                        self.installFaceModelsFromLocalURL(archiveURL, removeSourceAfter: true, expectedGen: myGen)
                    case .failure(let err):
                        let nsErr = err as NSError
                        self.faceModelsBusy = false
                        self.faceModelsProgress = 0
                        self.faceModelsStatusText = ""
                        if nsErr.domain == NSURLErrorDomain && nsErr.code == NSURLErrorCancelled {
                            return
                        }
                        self.faceModelsError = OPDL10n.s(
                            en: "Download failed (\(err.localizedDescription)). You can also import \(OPDFaceModelManifest.archiveAssetName) locally.",
                            zh: "下载失败（\(err.localizedDescription)）。也可以先在浏览器下载 \(OPDFaceModelManifest.archiveAssetName) 后点击「本地导入」。"
                        )
                    }
                }
            }
        )
        let cfg = URLSessionConfiguration.ephemeral
        cfg.timeoutIntervalForRequest = 30
        cfg.timeoutIntervalForResource = 300
        let session = URLSession(configuration: cfg, delegate: delegate, delegateQueue: nil)
        let task = session.downloadTask(with: url)
        activeModelDownloadDelegate = delegate
        activeModelSession = session
        activeModelDownloadTask = task
        task.resume()
    }

    func pickAndImportFaceModels() {
        guard !faceModelsBusy else { return }
        let panel = NSOpenPanel()
        panel.title = OPDL10n.s(
            en: "Select Face Models Archive or Folder",
            zh: "选择面容模型包（.tar.gz）或模型目录"
        )
        panel.message = OPDL10n.s(
            en: "Choose \(OPDFaceModelManifest.archiveAssetName) or a folder containing yunet.mnn, sface.mnn, and minifasnet.mnn.",
            zh: "请选择 \(OPDFaceModelManifest.archiveAssetName) 压缩包，或包含 yunet.mnn / sface.mnn / minifasnet.mnn 的目录。"
        )
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        panel.allowedContentTypes = [.gzip, .folder, .data]
        guard panel.runModal() == .OK, let picked = panel.url else { return }
        faceModelOpGen &+= 1
        let myGen = faceModelOpGen
        faceModelsBusy = true
        faceModelsCanCancel = false
        faceModelsProgress = 1.0
        faceModelsError = ""
        installFaceModelsFromLocalURL(picked, removeSourceAfter: false, expectedGen: myGen)
    }

    nonisolated private static func readBoundedOutput(_ pipe: Pipe, maxBytes: Int) -> String? {
        let fh = pipe.fileHandleForReading
        var out = Data()
        while out.count <= maxBytes {
            guard let chunk = try? fh.read(upToCount: 8192), !chunk.isEmpty else {
                break
            }
            out.append(chunk)
        }
        if out.count > maxBytes {
            return nil
        }
        return String(data: out, encoding: .utf8)
    }

    private func installFaceModelsFromLocalURL(_ url: URL, removeSourceAfter: Bool, expectedGen: UInt64) {
        faceModelsStatusText = OPDL10n.s(en: "Verifying SHA-256 & installing models…", zh: "正在校验 SHA-256 并安装模型…")
        Task.detached(priority: .userInitiated) {
            let fm = FileManager.default
            var scratchDirs: [URL] = []
            defer {
                for dir in scratchDirs { try? fm.removeItem(at: dir) }
                if removeSourceAfter { try? fm.removeItem(at: url) }
            }

            func finishFailure(_ msg: String) async {
                await MainActor.run {
                    guard self.faceModelOpGen == expectedGen else { return }
                    self.faceModelsBusy = false
                    self.faceModelsCanCancel = false
                    self.faceModelsProgress = 0
                    self.faceModelsStatusText = ""
                    self.faceModelsError = msg
                }
            }

            let stageRoot: URL
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: url.path, isDirectory: &isDir) else {
                await finishFailure(OPDL10n.s(en: "Selected file does not exist.", zh: "所选文件不存在。"))
                return
            }

            if isDir.boolValue {
                stageRoot = url
            } else {
                let sz = (try? url.resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 0
                if sz <= 0 || UInt64(sz) > OPDFaceModelManifest.maxArchiveBytes {
                    await finishFailure(OPDL10n.s(en: "Archive size out of expected bounds.", zh: "压缩包大小异常。"))
                    return
                }
                func runTarInspect(_ flags: String) -> String? {
                    let proc = Process()
                    proc.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
                    proc.arguments = [flags, url.path]
                    var env = ProcessInfo.processInfo.environment
                    env["LC_ALL"] = "C"
                    proc.environment = env
                    let pipe = Pipe()
                    proc.standardOutput = pipe
                    proc.standardError = FileHandle.nullDevice
                    do {
                        try proc.run()
                    } catch {
                        return nil
                    }
                    let text = Self.readBoundedOutput(pipe, maxBytes: OPDFaceModelTarGuard.maxListingBytes)
                    try? pipe.fileHandleForReading.close()
                    if text == nil {
                        proc.terminate()
                    }
                    proc.waitUntilExit()
                    guard proc.terminationStatus == 0 else { return nil }
                    return text
                }
                guard let rawList = runTarInspect("-tzf"),
                      OPDFaceModelTarGuard.validateTarListing(rawList),
                      let verboseList = runTarInspect("-tvzf"),
                      OPDFaceModelTarGuard.validateVerboseTarListing(verboseList) else {
                    await finishFailure(OPDL10n.s(en: "Invalid or unsafe model archive.", zh: "模型压缩包格式无效或不安全。"))
                    return
                }

                let tmp = fm.temporaryDirectory.appendingPathComponent("opd-face-stage-\(UUID().uuidString)")
                do {
                    try fm.createDirectory(at: tmp, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
                } catch {
                    await finishFailure(error.localizedDescription)
                    return
                }
                scratchDirs.append(tmp)
                let extractProc = Process()
                extractProc.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
                extractProc.arguments = ["-xzf", url.path, "-C", tmp.path, "--no-same-owner", "--no-same-permissions"]
                extractProc.standardOutput = FileHandle.nullDevice
                extractProc.standardError = FileHandle.nullDevice
                do {
                    try extractProc.run()
                    extractProc.waitUntilExit()
                    guard extractProc.terminationStatus == 0 else {
                        await finishFailure(OPDL10n.s(en: "Failed to extract archive.", zh: "解压模型包失败。"))
                        return
                    }
                } catch {
                    await finishFailure(error.localizedDescription)
                    return
                }
                stageRoot = tmp
            }

            let verifyResult = OPDFaceModelStagingVerifier.resolveAndVerifyDirectory(at: stageRoot)
            let verifiedDir: URL
            switch verifyResult {
            case .success(let dir):
                verifiedDir = dir
            case .failure(let err):
                let msg: String
                switch err {
                case .missingFile(let f):
                    msg = OPDL10n.s(en: "Missing model file: \(f)", zh: "缺少模型文件：\(f)")
                case .symlinkRejected(let f):
                    msg = OPDL10n.s(en: "Unsafe symlink rejected: \(f)", zh: "拒绝非法符号链接：\(f)")
                case .sizeMismatch(let f, _, _):
                    msg = OPDL10n.s(en: "Model file size mismatch: \(f)", zh: "模型文件大小不匹配：\(f)")
                case .hashMismatch(let f):
                    msg = OPDL10n.s(en: "SHA-256 verification failed: \(f)", zh: "模型 SHA-256 校验失败：\(f)")
                case .unreadable(let f):
                    msg = OPDL10n.s(en: "Cannot read model file: \(f)", zh: "无法读取模型文件：\(f)")
                }
                await finishFailure(msg)
                return
            }

            // For local folder imports (e.g. ~/Downloads, ~/Desktop), stage the 3 verified
            // files into a non-TCC 0700 temp directory so root opd-unlockd never hits EPERM
            // or symlink ELOOP on user-picked paths.
            let daemonStageDir: URL
            if isDir.boolValue {
                let copyStage = fm.temporaryDirectory.appendingPathComponent("opd-face-import-\(UUID().uuidString)")
                do {
                    try fm.createDirectory(at: copyStage, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
                    scratchDirs.append(copyStage)
                    for spec in OPDFaceModelManifest.specs {
                        let src = verifiedDir.appendingPathComponent(spec.filename)
                        let dst = copyStage.appendingPathComponent(spec.filename)
                        try fm.copyItem(at: src, to: dst)
                    }
                } catch {
                    await finishFailure(OPDL10n.s(
                        en: "Failed to stage local models: \(error.localizedDescription)",
                        zh: "暂存本地模型失败：\(error.localizedDescription)"
                    ))
                    return
                }
                daemonStageDir = copyStage
            } else {
                daemonStageDir = verifiedDir
            }

            // Root opd-unlockd independently re-verifies exact sizes + pinned SHA-256s via O_NOFOLLOW.
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "install_face_models",
                "dir": daemonStageDir.path,
            ], timeoutSec: 30)

            await MainActor.run {
                guard self.faceModelOpGen == expectedGen else { return }
                self.faceModelsBusy = false
                self.faceModelsCanCancel = false
                self.faceModelsProgress = 0
                self.faceModelsStatusText = ""
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.faceModelsError = ""
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(
                        en: "Face models verified and installed. You can now set up Face Unlock.",
                        zh: "面容模型已校验并安装完成，现在可以设置面容解锁了。"
                    )
                } else {
                    self.faceModelsError = OPDL10n.s(
                        en: "Install failed: \(Self.formatDaemonError(resp))",
                        zh: "安装失败：\(Self.formatDaemonError(resp))"
                    )
                }
            }
        }
    }

    func updateFacePrefs(enabled: Bool? = nil,
                         requireLiveness: Bool? = nil,
                         password: String? = nil,
                         completion: ((Bool, String) -> Void)? = nil) {
        var req: [String: Any] = ["cmd": "set_face_prefs"]
        if let e = enabled { req["faceEnabled"] = e }
        if let l = requireLiveness { req["faceRequireLiveness"] = l }
        if let pw = password {
            req["username"] = username
            req["password"] = pw
        }
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(req)
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    completion?(true, "")
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password")
                        ? OPDL10n.s(en: "Incorrect macOS login password", zh: "系统登录密码错误")
                        : OPDL10n.s(en: "Update failed: \(Self.formatDaemonError(resp))", zh: "修改失败：\(Self.formatDaemonError(resp))")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion?(false, msg)
                }
            }
        }
    }

    func saveFaceTemplates(templatesHex: String,
                           templateCount: Int,
                           password: String,
                           requireLiveness: Bool,
                           completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_face",
                "username": user,
                "password": password,
                "templatesHex": templatesHex,
                "templateCount": templateCount,
                "requireLiveness": requireLiveness,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Face unlock enrolled (\(templateCount) poses)", zh: "已录入面容解锁（\(templateCount) 组多角度特征）")
                    completion(true, self.feedbackText)
                } else {
                    let msg = OPDL10n.s(en: "Face save failed: \(Self.formatDaemonError(resp))",
                                        zh: "保存面容失败：\(Self.formatDaemonError(resp))")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func deleteFace(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "delete_face",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Face data deleted", zh: "已删除面容解锁数据")
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password")
                        ? OPDL10n.s(en: "Incorrect macOS login password", zh: "系统登录密码错误")
                        : OPDL10n.s(en: "Delete failed: \(Self.formatDaemonError(resp))", zh: "删除失败：\(Self.formatDaemonError(resp))")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func updatePrefs(defaultMode: String? = nil, handedness: String? = nil, hidePattern: Bool? = nil) {
        var req: [String: Any] = ["cmd": "set_prefs"]
        if let dm = defaultMode { req["defaultMode"] = dm; self.defaultMode = dm }
        if let h = handedness { req["handedness"] = h; self.handedness = h }
        if let hp = hidePattern { req["hidePattern"] = hp; self.hidePattern = hp }
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(req)
            await MainActor.run { self.apply(resp) }
        }
    }

    private static func formatDaemonError(_ resp: [String: Any]?, fallback: String = "daemon_unreachable") -> String {
        let err = (resp?["error"] as? String) ?? fallback
        if let detail = (resp?["detail"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines),
           !detail.isEmpty, detail != err {
            return "\(err)（\(detail)）"
        }
        return err
    }

    /// The service wants the macOS password for this, as for switching on.
    func disableUnlock(password: String, reenableAutoLogin: Bool = false, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "disable_authdb",
                "username": user,
                "password": password,
                "reenableAutoLogin": reenableAutoLogin,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Native login screen restored", zh: "已安全还原原生登录界面")
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "服务未响应"
                    let msg = (err == "invalid_macos_password") ? "系统登录密码不正确" : "停用失败：\(Self.formatDaemonError(resp, fallback: "服务未响应"))"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func enableUnlock(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "enable_authdb",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Touch PIN/pattern lock enabled", zh: "已启用触控 PIN / 手势锁屏")
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password")
                        ? OPDL10n.s(en: "Incorrect macOS login password", zh: "系统登录密码不正确")
                        : OPDL10n.s(en: "Activation failed: \(Self.formatDaemonError(resp))", zh: "启用失败：\(Self.formatDaemonError(resp))")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func savePin(pin: String, password: String, autoEnable: Bool, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_pin",
                "username": user,
                "password": password,
                "secret": pin,
            ])
            if (resp?["ok"] as? Bool) == true && autoEnable {
                let enResp = OPDUnlockDaemonClient.send([
                    "cmd": "enable_authdb",
                    "username": user,
                    "password": password,
                ])
                await MainActor.run {
                    self.busy = false
                    if (enResp?["ok"] as? Bool) == true {
                        self.apply(enResp)
                        self.feedbackIsError = false
                        self.feedbackText = OPDL10n.s(en: "\(pin.count)-digit PIN saved and touch unlock enabled", zh: "已保存 \(pin.count) 位 PIN 并启用触控解锁")
                        completion(true, self.feedbackText)
                    } else {
                        self.apply(resp)
                        if enResp == nil { self.daemonReachable = false }
                        let msg = OPDL10n.s(en: "Saved \(pin.count)-digit PIN, but failed to enable touch unlock: \(Self.formatDaemonError(enResp))", zh: "已保存 \(pin.count) 位 PIN，但未能启用触控锁屏：\(Self.formatDaemonError(enResp))")
                        self.feedbackIsError = true
                        self.feedbackText = msg
                        completion(false, msg)
                    }
                }
                return
            }
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "\(pin.count)-digit PIN updated", zh: "已更新 \(pin.count) 位 PIN 密码")
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password")
                        ? OPDL10n.s(en: "Incorrect macOS login password", zh: "系统登录密码错误")
                        : OPDL10n.s(en: "Failed to save: \(Self.formatDaemonError(resp))", zh: "保存失败：\(Self.formatDaemonError(resp))")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func savePattern(nodes: [Int], password: String, autoEnable: Bool, completion: @escaping (Bool, String) -> Void) {
        let user = username
        let patStr = nodes.map(String.init).joined(separator: "-")
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_pattern",
                "username": user,
                "password": password,
                "secret": patStr,
            ])
            if (resp?["ok"] as? Bool) == true && autoEnable {
                let enResp = OPDUnlockDaemonClient.send([
                    "cmd": "enable_authdb",
                    "username": user,
                    "password": password,
                ])
                await MainActor.run {
                    self.busy = false
                    if (enResp?["ok"] as? Bool) == true {
                        self.apply(enResp)
                        self.feedbackIsError = false
                        self.feedbackText = OPDL10n.s(en: "Gesture saved and touch unlock enabled", zh: "已保存手势并启用触控解锁")
                        completion(true, self.feedbackText)
                    } else {
                        self.apply(resp)
                        if enResp == nil { self.daemonReachable = false }
                        let msg = OPDL10n.s(en: "Saved gesture, but failed to enable touch unlock: \(Self.formatDaemonError(enResp))", zh: "已保存手势，但未能启用触控锁屏：\(Self.formatDaemonError(enResp))")
                        self.feedbackIsError = true
                        self.feedbackText = msg
                        completion(false, msg)
                    }
                }
                return
            }
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Updated 3×3 pattern", zh: "已更新 3×3 九宫格手势")
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password")
                        ? OPDL10n.s(en: "Incorrect macOS login password", zh: "系统登录密码错误")
                        : OPDL10n.s(en: "Failed to save: \(Self.formatDaemonError(resp))", zh: "保存失败：\(Self.formatDaemonError(resp))")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func resetLockout(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "reset_lockout",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Error count reset", zh: "已重置错误计数")
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "failed"
                    self.feedbackIsError = true
                    self.feedbackText = (err == "invalid_macos_password") ? OPDL10n.s(en: "Incorrect macOS login password", zh: "系统登录密码错误") : OPDL10n.s(en: "Reset failed", zh: "重置失败")
                    completion(false, self.feedbackText)
                }
            }
        }
    }
}

// MARK: - Interactive 3x3 Pattern Recorder (for OPDTouchControl Settings)

@available(macOS 26.0, *)
struct OPDMiniPatternRecorder: View {
    @Binding var recordedNodes: [Int]
    @State private var currentPoint: CGPoint? = nil
    @State private var dragging = false

    private let size: CGFloat = 192
    private var spacing: CGFloat { size / 3.0 }

    private func center(for i: Int) -> CGPoint {
        CGPoint(x: spacing * (CGFloat(i % 3) + 0.5), y: spacing * (CGFloat(i / 3) + 0.5))
    }

    private func midpoint(_ a: Int, _ b: Int) -> Int? {
        let ar = a / 3, ac = a % 3, br = b / 3, bc = b % 3
        let dr = ar - br, dc = ac - bc
        if (dr == 0 && abs(dc) == 2) || (dc == 0 && abs(dr) == 2) || (abs(dr) == 2 && abs(dc) == 2) {
            return ((ar + br) / 2) * 3 + ((ac + bc) / 2)
        }
        return nil
    }

    private func hit(_ pt: CGPoint) -> Int? {
        for i in 0..<9 {
            let c = center(for: i)
            let dx = pt.x - c.x, dy = pt.y - c.y
            if dx * dx + dy * dy <= 24 * 24 { return i }
        }
        return nil
    }

    var body: some View {
        ZStack {
            Canvas { ctx, _ in
                guard !recordedNodes.isEmpty else { return }
                var p = Path()
                p.move(to: center(for: recordedNodes[0]))
                for n in recordedNodes.dropFirst() { p.addLine(to: center(for: n)) }
                if dragging, let cp = currentPoint { p.addLine(to: cp) }
                ctx.stroke(p, with: .color(kUnlockBlue.opacity(0.9)),
                           style: StrokeStyle(lineWidth: 3.5, lineCap: .round, lineJoin: .round))
            }
            ForEach(0..<9, id: \.self) { i in
                let on = recordedNodes.contains(i)
                Circle()
                    .fill(on ? Color.white : Color.white.opacity(0.18))
                    .frame(width: 34, height: 34)
                    .overlay(
                        Circle()
                            .fill(on ? kUnlockBlue : Color.white.opacity(0.75))
                            .frame(width: on ? 12 : 8, height: on ? 12 : 8)
                    )
                    .position(center(for: i))
            }
        }
        .frame(width: size, height: size)
        .background(Color.white.opacity(0.06), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
        .contentShape(Rectangle())
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { v in
                    if !dragging {
                        dragging = true
                        recordedNodes = []
                    }
                    currentPoint = v.location
                    if let h = hit(v.location), !recordedNodes.contains(h) {
                        if let prev = recordedNodes.last, let m = midpoint(prev, h), !recordedNodes.contains(m) {
                            recordedNodes.append(m)
                        }
                        recordedNodes.append(h)
                    }
                }
                .onEnded { _ in
                    dragging = false
                    currentPoint = nil
                }
        )
    }
}

// MARK: - Inline Liquid Glass "触控解锁" Card inside OPDControlCenterPanelView

enum OPDUnlockEditorMode {
    case none
    case pin
    case pattern
    case enableAuth
    case disableAuth
    case syncPassword
    case enableFace
    case disableFaceLiveness
    case deleteFace
}

@available(macOS 26.0, *)
struct OPDUnlockControlCard: View {
    private enum FocusField: Hashable {
        case macosPassword
        case newPin
    }

    @ObservedObject var unlockStore: OPDUnlockSettingsStore
    @Binding var expanded: Bool
    let onDismissPanel: () -> Void
    var onRequestKeyboard: ((Bool) -> Void)? = nil

    @State private var editor: OPDUnlockEditorMode = .none
    @State private var autoEnableOnSave: Bool = false
    @State private var macosPassword: String = ""
    @State private var newPin: String = ""
    @State private var recordedPattern: [Int] = []
    @State private var localMsg: String = ""
    @State private var localErr: Bool = false
    @FocusState private var focusedField: FocusField?

    private var cardPresentation: OPDUnlockCardPresentation {
        OPDUnlockCardPresentation.resolve(
            daemonReachable: unlockStore.daemonReachable,
            authdbEnabled: unlockStore.authdbEnabled,
            pinEnabled: unlockStore.pinEnabled,
            patternEnabled: unlockStore.patternEnabled,
            defaultMode: unlockStore.defaultMode,
            pinLength: unlockStore.pinLength,
            preferNativeAquaLockScreen: unlockStore.preferNativeAquaLockScreen
        )
    }

    private var subtitleText: String {
        cardPresentation.subtitleText
    }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Button {
                    withAnimation(.snappy(duration: 0.22)) {
                        expanded.toggle()
                        if expanded { unlockStore.refresh() }
                    }
                } label: {
                    HStack(spacing: 10) {
                        ZStack {
                            Circle()
                                .fill(unlockStore.authdbEnabled ? Color.white : Color.white.opacity(0.18))
                                .frame(width: 32, height: 32)
                            Image(systemName: unlockStore.authdbEnabled ? "lock.shield.fill" : "lock.fill")
                                .font(.system(size: 14.5, weight: .semibold))
                                .foregroundStyle(unlockStore.authdbEnabled ? kUnlockBlue : Color.white.opacity(0.92))
                        }
                        VStack(alignment: .leading, spacing: 1) {
                            Text(OPDL10n.s(en: "Touch to unlock", zh: "触控解锁"))
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(.white)
                                .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                            Text(subtitleText)
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(unlockStore.authdbEnabled ? 0.92 : 0.72))
                                .lineLimit(1)
                        }
                        Spacer(minLength: 0)
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)

                // Quick Lock Screen button
                Button {
                    onDismissPanel()
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) {
                        OPDUnlockDaemonClient.triggerLockScreen()
                    }
                } label: {
                    Image(systemName: "lock.fill")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.92))
                        .frame(width: 28, height: 28)
                        .background(Color.white.opacity(0.16), in: Circle())
                }
                .buttonStyle(.plain)
                .help(OPDL10n.s(en: "Lock screen now", zh: "立即锁屏"))

                Button {
                    withAnimation(.snappy(duration: 0.22)) {
                        expanded.toggle()
                        if expanded { unlockStore.refresh() }
                    }
                } label: {
                    Image(systemName: "chevron.right")
                        .font(.system(size: 10.5, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.82))
                        .rotationEffect(.degrees(expanded ? 90 : 0))
                        .frame(width: 24, height: 28)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 9)

            if expanded {
                Rectangle()
                    .fill(Color.white.opacity(0.18))
                    .frame(height: 0.75)
                    .padding(.horizontal, 12)

                VStack(alignment: .leading, spacing: 9) {
                    // Master Enable / Disable switch
                    HStack {
                        Text(OPDL10n.s(en: "Enable large-button PIN/pattern lock", zh: "启用大按钮 PIN / 手势锁屏"))
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.95))
                        Spacer()
                        Toggle("", isOn: Binding(
                            get: { unlockStore.authdbEnabled },
                            set: { wantOn in
                                if !wantOn {
                                    editor = .disableAuth
                                    macosPassword = ""
                                    localMsg = ""
                                } else if unlockStore.pinEnabled || unlockStore.patternEnabled {
                                    editor = .enableAuth
                                    macosPassword = ""
                                    localMsg = ""
                                } else {
                                    autoEnableOnSave = true
                                    editor = .pin
                                    macosPassword = ""
                                    newPin = ""
                                    localMsg = ""
                                }
                            }
                        ))
                        .labelsHidden()
                        .toggleStyle(.switch)
                        .controlSize(.mini)
                    }

                    if cardPresentation.showsNativeAquaLockToggle {
                        HStack(spacing: 8) {
                            VStack(alignment: .leading, spacing: 3) {
                                Text(OPDL10n.s(en: "Native Aqua Lock Screen (Floating PIN)", zh: "原生 Aqua 锁屏（悬浮液态 PIN）"))
                                    .font(.system(size: 11.5, weight: .medium))
                                    .foregroundStyle(.white.opacity(0.95))
                                Text(OPDL10n.s(en: "Keeps native wallpaper, clock & remote desktop; double-tap the password field or tap the left button for Liquid Glass PIN / pattern / QWERTY.", zh: "保留原生壁纸、时钟与远程桌面；锁屏后双击密码框或点左侧按钮即可弹出液态玻璃 PIN / 手势 / 紧凑全键盘。"))
                                    .font(.system(size: 10.2))
                                    .foregroundStyle(.white.opacity(0.74))
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                            Spacer()
                            Toggle(OPDL10n.s(en: "Native Aqua Lock Screen", zh: "原生 Aqua 锁屏"), isOn: Binding(
                                get: { unlockStore.preferNativeAquaLockScreen },
                                set: { unlockStore.setPreferNativeAquaLockScreen($0) }
                            ))
                            .labelsHidden()
                            .toggleStyle(.switch)
                            .controlSize(.mini)
                        }
                    }

                    // Default Unlock Method picker
                    HStack {
                        Text(OPDL10n.s(en: "Default mode", zh: "默认方式"))
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        HStack(spacing: 4) {
                            modeChoiceChip(OPDL10n.s(en: "PIN", zh: "PIN 密码"), icon: "circle.grid.3x3.fill",
                                           active: unlockStore.defaultMode == "pin",
                                           enabled: unlockStore.pinEnabled) {
                                unlockStore.updatePrefs(defaultMode: "pin")
                            }
                            modeChoiceChip(OPDL10n.s(en: "3×3 Pattern", zh: "九宫格手势"), icon: "point.3.connected.trianglepath.dotted",
                                           active: unlockStore.defaultMode == "pattern",
                                           enabled: unlockStore.patternEnabled) {
                                unlockStore.updatePrefs(defaultMode: "pattern")
                            }
                        }
                    }

                    // One-handed bias picker
                    HStack {
                        Text(OPDL10n.s(en: "One-handed bias", zh: "单手偏置"))
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        HStack(spacing: 4) {
                            handChoiceChip(OPDL10n.s(en: "Left", zh: "偏左"), icon: "arrow.left.to.line", key: "left")
                            handChoiceChip(OPDL10n.s(en: "Center", zh: "居中"), icon: "align.horizontal.center.fill", key: "center")
                            handChoiceChip(OPDL10n.s(en: "Right", zh: "偏右"), icon: "arrow.right.to.line", key: "right")
                        }
                    }

                    // Hide pattern trail toggle
                    HStack {
                        Text(OPDL10n.s(en: "Gesture privacy mode (hidden connections)", zh: "手势隐私模式（隐藏连线）"))
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        Toggle("", isOn: Binding(
                            get: { unlockStore.hidePattern },
                            set: { unlockStore.updatePrefs(hidePattern: $0) }
                        ))
                        .labelsHidden()
                        .toggleStyle(.switch)
                        .controlSize(.mini)
                    }

                    // Plan B Hybrid Dual-Track 120Hz Curtain Lock toggle (available for all OPDUnlock users)
                    if unlockStore.authdbEnabled && !unlockStore.preferNativeAquaLockScreen {
                        HStack {
                            Text(OPDL10n.s(en: "120Hz smooth curtain lock (0ms resume)", zh: "120Hz 丝滑帷幕热锁屏（零切会话）"))
                                .font(.system(size: 11, weight: .medium))
                                .foregroundStyle(.white.opacity(0.86))
                            Spacer()
                            Toggle("", isOn: Binding(
                                get: { unlockStore.preferHotCurtainLock },
                                set: { unlockStore.setPreferHotCurtainLock($0) }
                            ))
                            .labelsHidden()
                            .toggleStyle(.switch)
                            .controlSize(.mini)
                        }
                    }

                    // Face Unlock section (iOS Face ID style enrollment + low-power sleep-aware unlock)
                    Rectangle()
                        .fill(Color.white.opacity(0.14))
                        .frame(height: 0.5)

                    VStack(alignment: .leading, spacing: 7) {
                        HStack(spacing: 6) {
                            Image(systemName: "faceid")
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(unlockStore.faceEnabled ? Color.green : .white.opacity(0.86))
                            Text(OPDL10n.s(en: "Face Unlock (2D)", zh: "面容解锁"))
                                .font(.system(size: 11.5, weight: .semibold))
                                .foregroundStyle(.white.opacity(0.95))
                            if unlockStore.faceEnrolled {
                                Text(OPDL10n.s(en: "\(unlockStore.faceTemplateCount) poses", zh: "已录 \(unlockStore.faceTemplateCount) 组特征"))
                                    .font(.system(size: 10, weight: .medium))
                                    .foregroundStyle(.white.opacity(0.68))
                            }
                            Spacer()
                            if unlockStore.faceEnrolled {
                                Toggle("", isOn: Binding(
                                    get: { unlockStore.faceEnabled },
                                    set: { wantOn in
                                        if wantOn {
                                            editor = .enableFace
                                            macosPassword = ""
                                            localMsg = ""
                                        } else {
                                            unlockStore.updateFacePrefs(enabled: false)
                                        }
                                    }
                                ))
                                .labelsHidden()
                                .toggleStyle(.switch)
                                .controlSize(.mini)
                            }
                        }

                        if unlockStore.faceEnrolled {
                            HStack {
                                Text(OPDL10n.s(en: "Anti-spoofing liveness check", zh: "活体防伪保护（防照片 / 屏幕）"))
                                    .font(.system(size: 11, weight: .medium))
                                    .foregroundStyle(.white.opacity(0.84))
                                Spacer()
                                Toggle("", isOn: Binding(
                                    get: { unlockStore.faceRequireLiveness },
                                    set: { wantOn in
                                        if wantOn {
                                            unlockStore.updateFacePrefs(requireLiveness: true)
                                        } else {
                                            editor = .disableFaceLiveness
                                            macosPassword = ""
                                            localMsg = ""
                                        }
                                    }
                                ))
                                .labelsHidden()
                                .toggleStyle(.switch)
                                .controlSize(.mini)
                            }
                        }

                        if !unlockStore.faceAssetsReady {
                            VStack(alignment: .leading, spacing: 6) {
                                if !unlockStore.faceWorkerReady {
                                    HStack(spacing: 6) {
                                        Image(systemName: "exclamationmark.triangle.fill")
                                            .font(.system(size: 11))
                                            .foregroundStyle(.orange)
                                        Text(OPDL10n.s(
                                            en: "Face inference engine (opd-face-worker) is not installed yet. Update OPDUnlock via System Update first.",
                                            zh: "尚未安装面容推理引擎（opd-face-worker），请先在「系统更新」中更新 OPDUnlock 随行套件。"
                                        ))
                                        .font(.system(size: 10.5, weight: .medium))
                                        .foregroundStyle(.white.opacity(0.86))
                                    }
                                } else if !unlockStore.faceModelsReady {
                                    Text(OPDL10n.s(
                                        en: "Local 2D Face Unlock requires open-source MNN models (~18 MB, 100% offline inference, SHA-256 verified).",
                                        zh: "本地 2D 面容解锁需要开源 MNN 模型（约 18 MB，100% 本地离线推理，安装前自动校验 SHA-256）。"
                                    ))
                                    .font(.system(size: 10.5, weight: .medium))
                                    .foregroundStyle(.white.opacity(0.78))

                                    if unlockStore.faceModelsBusy {
                                        HStack(spacing: 8) {
                                            ProgressView(value: unlockStore.faceModelsProgress > 0 ? unlockStore.faceModelsProgress : 0.05)
                                                .progressViewStyle(.linear)
                                                .tint(kUnlockBlue)
                                            if unlockStore.faceModelsCanCancel {
                                                Button(OPDL10n.s(en: "Cancel", zh: "取消")) {
                                                    unlockStore.cancelFaceModelDownload()
                                                }
                                                .buttonStyle(.bordered)
                                                .controlSize(.mini)
                                            }
                                        }
                                        if !unlockStore.faceModelsStatusText.isEmpty {
                                            Text(unlockStore.faceModelsStatusText)
                                                .font(.system(size: 10))
                                                .foregroundStyle(.white.opacity(0.74))
                                        }
                                    } else {
                                        HStack(spacing: 6) {
                                            actionPill(icon: "arrow.down.circle.fill",
                                                       label: OPDL10n.s(en: "Download Models (~18 MB)", zh: "一键下载面容模型（约 18 MB）")) {
                                                unlockStore.downloadAndInstallFaceModels()
                                            }
                                            actionPill(icon: "folder",
                                                       label: OPDL10n.s(en: "Import Local", zh: "本地导入")) {
                                                unlockStore.pickAndImportFaceModels()
                                            }
                                        }
                                    }
                                    if !unlockStore.faceModelsError.isEmpty {
                                        Text(unlockStore.faceModelsError)
                                            .font(.system(size: 10, weight: .medium))
                                            .foregroundStyle(.orange)
                                    }
                                }
                            }
                            .padding(8)
                            .background(RoundedRectangle(cornerRadius: 9).fill(Color.white.opacity(0.06)))
                        }

                        if unlockStore.faceEnrolled && (unlockStore.preferNativeAquaLockScreen || !unlockStore.authdbEnabled) {
                            Text(OPDL10n.s(en: "2D Face Unlock applies in Curtain / LoginWindow lock modes.", zh: "当前为原生锁屏模式；2D 面容解锁将在切回帷幕或大按钮登录窗后生效。"))
                                .font(.system(size: 10))
                                .foregroundStyle(.white.opacity(0.68))
                                .fixedSize(horizontal: false, vertical: true)
                        }

                        HStack(spacing: 6) {
                            if unlockStore.faceAssetsReady {
                                actionPill(icon: "faceid",
                                           label: unlockStore.faceEnrolled
                                               ? OPDL10n.s(en: "Re-enroll Face", zh: "重新录入面容")
                                               : OPDL10n.s(en: "Set Up Face Unlock", zh: "设置面容解锁")) {
                                    onDismissPanel()
                                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) {
                                        OPDFaceEnrollWindowController.shared.present(unlockStore: unlockStore)
                                    }
                                }
                            }
                            if unlockStore.authdbEnabled {
                                actionPill(icon: "lock.shield",
                                           label: OPDL10n.s(en: "Hard Lock", zh: "彻底硬锁")) {
                                    onDismissPanel()
                                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) {
                                        OPDUnlockDaemonClient.triggerLockScreen(forceHardLock: true)
                                    }
                                }
                            }
                            if unlockStore.faceEnrolled {
                                actionPill(icon: "trash",
                                           label: OPDL10n.s(en: "Delete Face", zh: "删除面容")) {
                                    editor = (editor == .deleteFace) ? .none : .deleteFace
                                    macosPassword = ""
                                    localMsg = ""
                                }
                            }
                        }
                    }

                    // Lockout status indicator if non-zero
                    if unlockStore.failCount > 0 || unlockStore.forceNativePassword {
                        HStack(spacing: 6) {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .font(.system(size: 11))
                                .foregroundStyle(.orange)
                            Text(unlockStore.forceNativePassword
                                 ? OPDL10n.s(en: "Locked: Use your macOS password to unlock", zh: "已锁定：需使用系统密码解锁")
                                 : OPDL10n.s(en: "Failed attempts: \(unlockStore.failCount)", zh: "累计错误 \(unlockStore.failCount) 次"))
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(0.88))
                            Spacer()
                        }
                    }

                    // Action buttons: Set PIN / Record Pattern / Sync Password
                    HStack(spacing: 6) {
                        actionPill(icon: "circle.grid.3x3.fill",
                                   label: unlockStore.pinEnabled ? OPDL10n.s(en: "Change PIN", zh: "改 PIN") : OPDL10n.s(en: "Set PIN", zh: "设 PIN")) {
                            autoEnableOnSave = false
                            editor = (editor == .pin) ? .none : .pin
                            macosPassword = ""
                            newPin = ""
                            localMsg = ""
                        }
                        actionPill(icon: "point.3.connected.trianglepath.dotted",
                                   label: unlockStore.patternEnabled ? OPDL10n.s(en: "Change gesture", zh: "改手势") : OPDL10n.s(en: "Record gestures", zh: "录手势")) {
                            autoEnableOnSave = false
                            editor = (editor == .pattern) ? .none : .pattern
                            macosPassword = ""
                            recordedPattern = []
                            localMsg = ""
                        }
                        actionPill(icon: "arrow.triangle.2.circlepath", label: OPDL10n.s(en: "Sync password", zh: "同步密码")) {
                            autoEnableOnSave = false
                            editor = (editor == .syncPassword) ? .none : .syncPassword
                            macosPassword = ""
                            newPin = ""
                            localMsg = ""
                        }
                    }

                    // Inline editor drawer
                    if editor != .none {
                        editorDrawer
                    }

                    if !unlockStore.feedbackText.isEmpty && editor == .none {
                        HStack(spacing: 5) {
                            Image(systemName: unlockStore.feedbackIsError ? "xmark.circle.fill" : "checkmark.circle.fill")
                                .font(.system(size: 11))
                                .foregroundStyle(unlockStore.feedbackIsError ? .red : .green)
                            Text(unlockStore.feedbackText)
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(0.88))
                        }
                    }
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 10)
            }
        }
        .glassEffect(.clear.tint(kUnlockGlassTint), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
        .onAppear {
            unlockStore.refresh()
        }
        .onChange(of: editor) { _, next in
            if next == .none {
                focusedField = nil
            } else {
                DispatchQueue.main.async {
                    focusedField = .macosPassword
                }
            }
        }
    }

    @ViewBuilder
    private var editorDrawer: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(editorTitle)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(.white.opacity(0.9))

            // Explicit .labelsHidden() + prompt prevents macOS grouped Form from turning the
            // placeholder title into an unclickable left-side static label and hiding the actual
            // plain NSSecureTextField at the trailing edge.
            HStack(spacing: 6) {
                SecureField(
                    "",
                    text: $macosPassword,
                    prompt: Text(OPDL10n.s(en: "Enter your current macOS login password", zh: "输入当前 macOS 登录密码校验")).foregroundStyle(Color.white.opacity(0.55))
                )
                .labelsHidden()
                .textFieldStyle(.plain)
                .font(.system(size: 12))
                .foregroundStyle(.white)
                .frame(maxWidth: .infinity, alignment: .leading)
                .focused($focusedField, equals: .macosPassword)
                .onSubmit {
                    if editor == .pin || editor == .syncPassword {
                        focusedField = .newPin
                    } else {
                        commitEditor()
                    }
                }

                if !macosPassword.isEmpty {
                    Button {
                        macosPassword = ""
                        focusedField = .macosPassword
                    } label: {
                        Image(systemName: "xmark.circle.fill")
                            .font(.system(size: 12))
                            .foregroundStyle(.white.opacity(0.60))
                    }
                    .buttonStyle(.plain)
                    .help("清空已输入密码")
                }

                if let onRequestKeyboard {
                    Button {
                        focusedField = .macosPassword
                        onRequestKeyboard(true)
                    } label: {
                        Image(systemName: "keyboard")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.84))
                            .frame(width: 24, height: 22)
                            .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 6, style: .continuous))
                    }
                    .buttonStyle(.plain)
                    .help("呼出虚拟键盘")
                }
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 6)
            .background(
                RoundedRectangle(cornerRadius: 8, style: .continuous)
                    .fill(Color.white.opacity(0.14))
                    .overlay(
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .stroke(
                                focusedField == .macosPassword ? kUnlockBlue.opacity(0.95) : Color.white.opacity(0.16),
                                lineWidth: focusedField == .macosPassword ? 1.25 : 0.75
                            )
                    )
            )
            .contentShape(Rectangle())
            .onTapGesture {
                focusedField = .macosPassword
                onRequestKeyboard?(false)
            }

            if editor == .pin || editor == .syncPassword {
                HStack(spacing: 6) {
                    SecureField(
                        "",
                        text: $newPin,
                        prompt: Text(OPDL10n.s(en: "Enter your 4 or 6 digit PIN", zh: "输入 4 或 6 位数字 PIN")).foregroundStyle(Color.white.opacity(0.55))
                    )
                    .labelsHidden()
                    .textFieldStyle(.plain)
                    .font(.system(size: 12))
                    .foregroundStyle(.white)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .focused($focusedField, equals: .newPin)
                    .onSubmit {
                        commitEditor()
                    }

                    if !newPin.isEmpty {
                        Button {
                            newPin = ""
                            focusedField = .newPin
                        } label: {
                            Image(systemName: "xmark.circle.fill")
                                .font(.system(size: 12))
                                .foregroundStyle(.white.opacity(0.60))
                        }
                        .buttonStyle(.plain)
                        .help("清空已输入 PIN")
                    }
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(Color.white.opacity(0.14))
                        .overlay(
                            RoundedRectangle(cornerRadius: 8, style: .continuous)
                                .stroke(
                                    focusedField == .newPin ? kUnlockBlue.opacity(0.95) : Color.white.opacity(0.16),
                                    lineWidth: focusedField == .newPin ? 1.25 : 0.75
                                )
                        )
                )
                .contentShape(Rectangle())
                .onTapGesture {
                    focusedField = .newPin
                    onRequestKeyboard?(false)
                }
            }

            if editor == .pattern {
                HStack {
                    Spacer()
                    OPDMiniPatternRecorder(recordedNodes: $recordedPattern)
                    Spacer()
                }
                Text(recordedPattern.count >= 4 ? OPDL10n.s(en: "\(recordedPattern.count) nodes recorded", zh: "已录制 \(recordedPattern.count) 个节点") : OPDL10n.s(en: "Connect at least 4 nodes", zh: "请至少连接 4 个节点"))
                    .font(.system(size: 10.5))
                    .foregroundStyle(.white.opacity(0.75))
            }

            if !localMsg.isEmpty {
                Text(localMsg)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(localErr ? Color.red.opacity(0.95) : Color.green)
            }

            HStack(spacing: 8) {
                Button(OPDL10n.s(en: "Cancel", zh: "取消")) {
                    focusedField = nil
                    editor = .none
                    macosPassword = ""
                    newPin = ""
                    recordedPattern = []
                }
                .buttonStyle(.plain)
                .font(.system(size: 11, weight: .medium))
                .foregroundStyle(.white.opacity(0.82))
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
                .background(Color.white.opacity(0.14), in: Capsule())

                Spacer()

                Button(unlockStore.busy ? OPDL10n.s(en: "Verifying...", zh: "校验中...") : (editor == .disableAuth ? OPDL10n.s(en: "Confirm Disable", zh: "确认停用") : OPDL10n.s(en: "Confirm & Save", zh: "确认保存"))) {
                    commitEditor()
                }
                .buttonStyle(.plain)
                .disabled(unlockStore.busy)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(kUnlockBlue)
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background(Color.white, in: Capsule())
            }
        }
        .padding(10)
        .background(Color.black.opacity(0.24), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
    }

    private var editorTitle: String {
        switch editor {
        case .pin:          return OPDL10n.s(en: "Set/modify numeric PIN (4–8 digits)", zh: "设置 / 修改数字 PIN（4–8 位）")
        case .pattern:      return OPDL10n.s(en: "Record 3×3 unlock pattern", zh: "录制 3×3 九宫格解锁手势")
        case .enableAuth:   return OPDL10n.s(en: "Verify your macOS password to enable touch unlock", zh: "校验系统密码以启用触控锁屏")
        case .disableAuth:  return OPDL10n.s(en: "Verify your macOS password to disable touch unlock", zh: "校验系统密码以停用触控锁屏")
        case .syncPassword: return OPDL10n.s(en: "Re-encrypt and synchronize the Vault after changing your macOS password", zh: "系统改密后重新加密同步 Vault")
        case .enableFace:   return OPDL10n.s(en: "Verify your macOS password to enable Face Unlock", zh: "校验系统密码以启用面容解锁")
        case .disableFaceLiveness: return OPDL10n.s(en: "Verify your macOS password to disable anti-spoofing liveness check", zh: "校验系统密码以关闭活体防伪保护（不建议）")
        case .deleteFace:   return OPDL10n.s(en: "Verify your macOS password to delete Face Unlock data", zh: "校验系统密码以删除面容数据")
        case .none:         return ""
        }
    }

    private func commitEditor() {
        localMsg = ""
        localErr = false
        guard !macosPassword.isEmpty else {
            localErr = true; localMsg = OPDL10n.s(en: "Please enter your current macOS login password first", zh: "请先输入当前 macOS 登录密码"); return
        }
        let pw = macosPassword
        switch editor {
        case .pin, .syncPassword:
            let digits = newPin.filter { $0.isASCII && $0.isNumber }
            guard digits.count >= 4 && digits.count <= 8 && digits == newPin else {
                localErr = true; localMsg = OPDL10n.s(en: "PIN must be 4–8 digits", zh: "PIN 需为 4–8 位纯数字"); return
            }
            let wantAutoEnable = autoEnableOnSave && editor == .pin
            unlockStore.savePin(pin: digits, password: pw, autoEnable: wantAutoEnable) { ok, msg in
                if ok { focusedField = nil; editor = .none; autoEnableOnSave = false; macosPassword = ""; newPin = "" }
                else { localErr = true; localMsg = msg }
            }
        case .pattern:
            guard recordedPattern.count >= 4 else {
                localErr = true; localMsg = OPDL10n.s(en: "Gestures need to be connected to at least 4 nodes", zh: "手势至少需连接 4 个节点"); return
            }
            unlockStore.savePattern(nodes: recordedPattern, password: pw, autoEnable: false) { ok, msg in
                if ok { focusedField = nil; editor = .none; autoEnableOnSave = false; macosPassword = ""; recordedPattern = [] }
                else { localErr = true; localMsg = msg }
            }
        case .enableAuth:
            unlockStore.enableUnlock(password: pw) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .disableAuth:
            unlockStore.disableUnlock(password: pw) { ok, msg in
                if ok { editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .enableFace:
            unlockStore.updateFacePrefs(enabled: true, password: pw) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .disableFaceLiveness:
            unlockStore.updateFacePrefs(requireLiveness: false, password: pw) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .deleteFace:
            unlockStore.deleteFace(password: pw) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .none:
            break
        }
    }

    @ViewBuilder
    private func modeChoiceChip(_ title: String, icon: String, active: Bool, enabled: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 9.5, weight: .semibold))
                Text(title).font(.system(size: 10.5, weight: .semibold))
            }
            .foregroundStyle(active ? kUnlockBlue : .white.opacity(enabled ? 0.90 : 0.40))
            .padding(.horizontal, 7)
            .padding(.vertical, 3)
            .background(active ? Color.white : Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
        .disabled(!enabled)
    }

    @ViewBuilder
    private func handChoiceChip(_ title: String, icon: String, key: String) -> some View {
        let on = (unlockStore.handedness == key)
        Button {
            unlockStore.updatePrefs(handedness: key)
        } label: {
            HStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 9, weight: .semibold))
                Text(title).font(.system(size: 10, weight: .semibold))
            }
            .foregroundStyle(on ? kUnlockBlue : .white.opacity(0.88))
            .padding(.horizontal, 7)
            .padding(.vertical, 3)
            .background(on ? Color.white : Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
    }

    @ViewBuilder
    private func actionPill(icon: String, label: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: icon).font(.system(size: 10, weight: .semibold))
                Text(label).font(.system(size: 10.5, weight: .semibold))
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 8)
            .padding(.vertical, 5)
            .frame(maxWidth: .infinity)
            .background(Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
    }
}
