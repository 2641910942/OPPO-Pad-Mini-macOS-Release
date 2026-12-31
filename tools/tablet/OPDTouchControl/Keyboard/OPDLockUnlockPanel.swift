// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDLockUnlockPanel — floating frosted-glass unlock popover hosted above the
// native Aqua lock screen's avatar and password field (PIN / pattern entry;
// full system password switches to the floating compact QWERTY popover).

import Combine
import Darwin
import SwiftUI

/// Sleep-aware monotonic clock (`CLOCK_MONOTONIC` advances across macOS sleep
/// while remaining immune to NTP / manual wall-clock step-backs).
func opdLockMonotonicNow() -> TimeInterval {
    Double(clock_gettime_nsec_np(CLOCK_MONOTONIC)) / 1_000_000_000.0
}

/// Same callback shape OPDUnlock's plugin uses, so the controller can be wired
/// to opd-unlockd's verify_pin / verify_pattern with no adapter.
typealias OPDLockVerifyDone = (_ ok: Bool, _ errCode: String?, _ failCnt: Int, _ cdRem: Int, _ triesLeft: Int, _ forceNat: Bool) -> Void

// MARK: - 120 Hz spring shake (ported from OPDUnlock OPDShakeEffect)

struct OPDLockShakeEffect: GeometryEffect {
    var animatableData: CGFloat

    func effectValue(size: CGSize) -> ProjectionTransform {
        let dx = sin(animatableData * .pi * 6.0) * 12.0 * (1.0 - min(animatableData, 1.0) * 0.25)
        return ProjectionTransform(CGAffineTransform(translationX: dx, y: 0))
    }
}

// MARK: - Floating unlock panel

struct OPDLockUnlockPanel: View {
    let pinEnabled: Bool
    let patternEnabled: Bool
    let initialMode: OPDLockUnlockMode
    let defaultMode: String
    let initialForceNative: Bool
    let hidePattern: Bool

    let onVerifyPin: (String, @escaping OPDLockVerifyDone) -> Void
    let onVerifyPattern: (String, @escaping OPDLockVerifyDone) -> Void
    let onSwitchToPassword: () -> Void
    let onDismiss: () -> Void

    @State private var mode: OPDLockUnlockMode
    @State private var enteredPin: String = ""
    @State private var isVerifying: Bool = false
    @State private var isErrorState: Bool = false
    @State private var errorShakeGeneration: UInt64 = 0
    @State private var shakeTrigger: CGFloat = 0
    @State private var bannerMessage: String
    @State private var cooldownSec: Int
    @State private var cooldownDeadline: TimeInterval?
    @State private var forceNative: Bool
    @State private var unlockedPulse: Bool = false
    @State private var unlockPulseTask: Task<Void, Never>?
    @State private var delayedPasswordSwitchTask: Task<Void, Never>?
    @State private var verifyGeneration: UInt64 = 0
    @State private var isCurrentlyPresented: Bool

    var autoSubmitLength: Int?
    var resetToken: Int = 0
    var lockoutGeneration: Int = 0
    var lockoutFailCount: Int = 0
    var lockoutCooldownRemaining: Int = 0
    var lockoutDeadline: TimeInterval? = nil
    var lockoutTriesUntilNextLock: Int = 0
    var embeddedInMorphShell: Bool = false
    var fixedCardSize: CGSize? = nil
    var isPresented: Bool = true
    var contentRevealed: Bool = true
    var reduceMotion: Bool = false
    var onForceNativePassword: ((_ markVaultCorrupt: Bool) -> Void)? = nil

    private static let unlockPulseTimeoutSec = 10.0

    init(
        pinEnabled: Bool,
        patternEnabled: Bool,
        initialMode: OPDLockUnlockMode,
        defaultMode: String = "pin",
        initialForceNative: Bool = false,
        hidePattern: Bool,
        autoSubmitLength: Int? = nil,
        initialFailCount: Int = 0,
        initialCooldownRemaining: Int = 0,
        initialTriesUntilNextLock: Int = 0,
        resetToken: Int = 0,
        lockoutGeneration: Int = 0,
        lockoutFailCount: Int = 0,
        lockoutCooldownRemaining: Int = 0,
        lockoutDeadline: TimeInterval? = nil,
        lockoutTriesUntilNextLock: Int = 0,
        embeddedInMorphShell: Bool = false,
        fixedCardSize: CGSize? = nil,
        isPresented: Bool = true,
        contentRevealed: Bool = true,
        reduceMotion: Bool = false,
        onForceNativePassword: ((_ markVaultCorrupt: Bool) -> Void)? = nil,
        onVerifyPin: @escaping (String, @escaping OPDLockVerifyDone) -> Void,
        onVerifyPattern: @escaping (String, @escaping OPDLockVerifyDone) -> Void,
        onSwitchToPassword: @escaping () -> Void,
        onDismiss: @escaping () -> Void
    ) {
        self.pinEnabled = pinEnabled
        self.patternEnabled = patternEnabled
        self.initialMode = initialMode
        self.defaultMode = defaultMode
        self.initialForceNative = initialForceNative
        self.hidePattern = hidePattern
        self.autoSubmitLength = autoSubmitLength
        self.resetToken = resetToken
        self.lockoutGeneration = lockoutGeneration
        self.lockoutFailCount = lockoutFailCount
        self.lockoutCooldownRemaining = lockoutCooldownRemaining
        self.lockoutDeadline = lockoutDeadline
        self.lockoutTriesUntilNextLock = lockoutTriesUntilNextLock
        self.embeddedInMorphShell = embeddedInMorphShell
        self.fixedCardSize = fixedCardSize
        self.isPresented = isPresented
        self.contentRevealed = contentRevealed
        self.reduceMotion = reduceMotion
        self.onForceNativePassword = onForceNativePassword
        self.onVerifyPin = onVerifyPin
        self.onVerifyPattern = onVerifyPattern
        self.onSwitchToPassword = onSwitchToPassword
        self.onDismiss = onDismiss
        // Initialise directly without waiting for .onAppear (which may never
        // fire when an NSHostingView is added hidden inside a private lock space).
        let startMode = OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: initialMode,
            pinEnabled: pinEnabled,
            patternEnabled: patternEnabled,
            defaultMode: defaultMode,
            forceNative: initialForceNative
        )
        _mode = State(initialValue: startMode)
        _forceNative = State(initialValue: initialForceNative)
        _isCurrentlyPresented = State(initialValue: isPresented)
        let now = opdLockMonotonicNow()
        let initDeadline: TimeInterval? = {
            if let d = lockoutDeadline {
                return OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: d, now: now) > 0 ? d : nil
            }
            let cd = max(0, initialCooldownRemaining)
            return cd > 0 ? now + TimeInterval(cd) : nil
        }()
        let initCd = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: initDeadline, now: now)
        _cooldownSec = State(initialValue: initCd)
        _cooldownDeadline = State(initialValue: initDeadline)
        if initCd > 0 {
            _bannerMessage = State(initialValue: "请 \(initCd) 秒后重试")
        } else if initialFailCount > 0 && initialTriesUntilNextLock > 0 {
            _bannerMessage = State(initialValue: "剩余 \(initialTriesUntilNextLock) 次机会")
        } else {
            _bannerMessage = State(initialValue: "")
        }
    }

    private var statusSyncKey: String {
        "\(pinEnabled ? 1 : 0)-\(patternEnabled ? 1 : 0)-\(defaultMode)-\(initialForceNative ? 1 : 0)"
    }

    private func armCooldown(_ seconds: Int, explicitDeadline: TimeInterval? = nil) {
        let now = opdLockMonotonicNow()
        let deadline: TimeInterval? = {
            if let explicitDeadline {
                return OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: explicitDeadline, now: now) > 0
                    ? explicitDeadline : nil
            }
            let clamped = max(0, seconds)
            return clamped > 0 ? now + TimeInterval(clamped) : nil
        }()
        let rem = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: deadline, now: now)
        cooldownSec = rem
        cooldownDeadline = deadline
        if rem > 0 {
            bannerMessage = "请 \(rem) 秒后重试"
        }
    }

    // MARK: Entry plumbing

    private var entryLocked: Bool { isVerifying || cooldownSec > 0 || forceNative || unlockedPulse }

    private func triggerErrorShake(_ msg: String) {
        bannerMessage = msg
        isErrorState = true
        errorShakeGeneration &+= 1
        let gen = errorShakeGeneration
        withAnimation(.linear(duration: 0.38)) {
            shakeTrigger += 1.0
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.55) {
            guard errorShakeGeneration == gen else { return }
            isErrorState = false
        }
    }

    private func handleDigit(_ d: String) {
        let maxLen = autoSubmitLength ?? OPDLockPinEntryBuffer.pinLengthRange.upperBound
        var st = OPDLockUnlockEntryState(enteredPin: enteredPin, bannerMessage: bannerMessage)
        let shouldSubmit = st.appendDigit(
            d,
            maxLength: maxLen,
            autoSubmitLength: autoSubmitLength,
            entryLocked: entryLocked
        )
        enteredPin = st.enteredPin
        bannerMessage = st.bannerMessage
        if shouldSubmit {
            submitPin()
        }
    }

    private func handleDelete() {
        var st = OPDLockUnlockEntryState(enteredPin: enteredPin, bannerMessage: bannerMessage)
        st.deleteLast(entryLocked: entryLocked)
        enteredPin = st.enteredPin
        bannerMessage = st.bannerMessage
    }

    private func submitPin() {
        guard !isVerifying, !enteredPin.isEmpty else { return }
        let pin = enteredPin
        verifyGeneration &+= 1
        let gen = verifyGeneration
        isVerifying = true
        onVerifyPin(pin) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            guard verifyGeneration == gen else { return }
            isVerifying = false
            if ok {
                markUnlocking()
                return
            }
            enteredPin = ""
            handleAuthFailure(errCode: errCode, failCnt: failCnt, cdRem: cdRem,
                              triesLeft: triesLeft, forceNat: forceNat)
        }
    }

    private func submitPattern(_ nodes: [Int]) {
        guard !entryLocked else { return }
        if nodes.count < 4 {
            triggerErrorShake("至少连接 4 个点")
            return
        }
        let patStr = nodes.map(String.init).joined(separator: "-")
        bannerMessage = ""
        verifyGeneration &+= 1
        let gen = verifyGeneration
        isVerifying = true
        onVerifyPattern(patStr) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            guard verifyGeneration == gen else { return }
            isVerifying = false
            if ok {
                markUnlocking()
                return
            }
            handleAuthFailure(errCode: errCode, failCnt: failCnt, cdRem: cdRem,
                              triesLeft: triesLeft, forceNat: forceNat)
        }
    }

    private func markUnlocking() {
        unlockPulseTask?.cancel()
        unlockedPulse = true
        bannerMessage = ""
        enteredPin = ""
        unlockPulseTask = Task { @MainActor in
            try? await Task.sleep(for: .seconds(Self.unlockPulseTimeoutSec))
            guard !Task.isCancelled, unlockedPulse else { return }
            unlockedPulse = false
            enteredPin = ""
            triggerErrorShake("解锁未生效，请重试")
        }
    }

    func resetEntry() {
        guard !unlockedPulse else { return }
        enteredPin = ""
    }

    func noteLockoutState(failCount: Int, cooldownRemaining: Int, deadline: TimeInterval?, triesUntilNextLock: Int) {
        guard !unlockedPulse else { return }
        let now = opdLockMonotonicNow()
        let effectiveRem = deadline.map { OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: $0, now: now) } ?? cooldownRemaining
        if effectiveRem > 0 {
            armCooldown(effectiveRem, explicitDeadline: deadline)
        } else if failCount > 0 && triesUntilNextLock > 0 {
            cooldownSec = 0
            cooldownDeadline = nil
            bannerMessage = "剩余 \(triesUntilNextLock) 次机会"
        } else {
            cooldownSec = 0
            cooldownDeadline = nil
            bannerMessage = ""
        }
    }

    private func scheduleDelayedPasswordSwitch(delayMs: Int) {
        delayedPasswordSwitchTask?.cancel()
        guard isCurrentlyPresented else { return }
        delayedPasswordSwitchTask = Task { @MainActor in
            try? await Task.sleep(for: .milliseconds(delayMs))
            guard !Task.isCancelled, isCurrentlyPresented else {
                delayedPasswordSwitchTask = nil
                return
            }
            delayedPasswordSwitchTask = nil
            switchMode(.password)
        }
    }

    private func cancelPendingTransientTasks() {
        verifyGeneration &+= 1
        errorShakeGeneration &+= 1
        isErrorState = false
        isVerifying = false
        unlockPulseTask?.cancel()
        unlockPulseTask = nil
        unlockedPulse = false
        delayedPasswordSwitchTask?.cancel()
        delayedPasswordSwitchTask = nil
        let rem = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(
            deadline: cooldownDeadline,
            now: opdLockMonotonicNow()
        )
        if rem <= 0 {
            cooldownSec = 0
            cooldownDeadline = nil
        }
        var st = OPDLockUnlockEntryState(enteredPin: enteredPin, bannerMessage: bannerMessage)
        st.clearForDismiss(hasActiveCooldown: rem > 0)
        enteredPin = st.enteredPin
        bannerMessage = st.bannerMessage
    }

    private func escalateForceNative(_ msg: String, markVaultCorrupt: Bool = false) {
        forceNative = true
        triggerErrorShake(msg)
        // Schedule the delayed morph BEFORE updating controller status so
        // .onChange(of: statusSyncKey) respects the 420 ms error banner beat
        // and keeps pattern mode intact instead of flashing to PIN.
        scheduleDelayedPasswordSwitch(delayMs: 420)
        onForceNativePassword?(markVaultCorrupt)
    }

    private func handleAuthFailure(errCode: String?, failCnt: Int, cdRem: Int, triesLeft: Int, forceNat: Bool) {
        if errCode == "cancelled" {
            return
        }
        if errCode == "non_ascii_password" {
            triggerErrorShake("密码含非 ASCII 字符，请用全键盘")
            scheduleDelayedPasswordSwitch(delayMs: 450)
            return
        }
        if errCode == "system_password_changed" {
            escalateForceNative("请用系统密码登录", markVaultCorrupt: false)
            return
        }
        if errCode == "vault_corrupt" || errCode == "daemon_unreachable" {
            escalateForceNative("已切换至系统密码", markVaultCorrupt: true)
            return
        }
        if errCode == "helper_unrecognised" {
            escalateForceNative("请用系统密码登录", markVaultCorrupt: false)
            return
        }
        if errCode == "lock_host_inactive" {
            triggerErrorShake("请重试")
            return
        }
        if forceNat {
            escalateForceNative("错误过多，已切系统密码", markVaultCorrupt: false)
            return
        }
        if cdRem > 0 {
            armCooldown(cdRem)
            triggerErrorShake("请 \(cdRem) 秒后重试")
            return
        }
        if triesLeft > 0 {
            triggerErrorShake("密码错误，剩 \(triesLeft) 次")
        } else {
            triggerErrorShake("验证失败，请重试")
        }
    }

    private func switchMode(_ next: OPDLockUnlockMode) {
        enteredPin = ""
        bannerMessage = ""
        if next == .password {
            verifyGeneration &+= 1
            isVerifying = false
            delayedPasswordSwitchTask?.cancel()
            delayedPasswordSwitchTask = nil
            onSwitchToPassword()
            return
        }
        mode = next
    }

    // MARK: Body

    var body: some View {
        Group {
            if unlockedPulse {
                unlockingCard
            } else {
                switch mode {
                case .pin:
                    pinContent
                case .pattern:
                    patternContent
                case .password:
                    pinContent
                }
            }
        }
        .modifier(OPDLockShakeEffect(animatableData: shakeTrigger))
        .animation(shakeTrigger > 0 ? .linear(duration: 0.38) : .default, value: shakeTrigger)
        .onAppear {
            isCurrentlyPresented = isPresented
        }
        .onDisappear {
            isCurrentlyPresented = false
            cancelPendingTransientTasks()
        }
        .onChange(of: isPresented) { _, shown in
            isCurrentlyPresented = shown
            if !shown {
                cancelPendingTransientTasks()
            } else if let deadline = cooldownDeadline,
                      OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(
                          deadline: deadline,
                          now: opdLockMonotonicNow()
                      ) <= 0 {
                cooldownSec = 0
                cooldownDeadline = nil
                if bannerMessage.contains("秒后重试") {
                    bannerMessage = ""
                }
            }
        }
        .onChange(of: statusSyncKey) { _, _ in
            forceNative = initialForceNative
            let hasPending = (delayedPasswordSwitchTask != nil)
            let rem = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(
                deadline: cooldownDeadline,
                now: opdLockMonotonicNow()
            )
            if rem <= 0 {
                cooldownSec = 0
                cooldownDeadline = nil
            }
            var st = OPDLockUnlockEntryState(enteredPin: enteredPin, bannerMessage: bannerMessage)
            st.reconcileForStatusSync(
                forceNative: initialForceNative,
                hasActiveCooldown: rem > 0,
                hasPendingDelayedSwitch: hasPending,
                failCount: lockoutFailCount,
                triesUntilNextLock: lockoutTriesUntilNextLock
            )
            bannerMessage = st.bannerMessage
            let reconciled = OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
                current: mode,
                pinEnabled: pinEnabled,
                patternEnabled: patternEnabled,
                defaultMode: defaultMode,
                forceNative: initialForceNative,
                hasPendingDelayedSwitch: hasPending
            )
            mode = reconciled
            if OPDLockUnlockPanelStatePolicy.shouldAutoSwitchOnStatusChange(
                reconciled: reconciled,
                isPresented: isPresented,
                hasPendingDelayedSwitch: hasPending
            ) {
                onSwitchToPassword()
            }
        }
        .onChange(of: resetToken) { _, _ in
            resetEntry()
        }
        .onChange(of: lockoutGeneration) { _, _ in
            noteLockoutState(
                failCount: lockoutFailCount,
                cooldownRemaining: lockoutCooldownRemaining,
                deadline: lockoutDeadline,
                triesUntilNextLock: lockoutTriesUntilNextLock
            )
        }
        // Sleep-aware monotonic on-demand cooldown loop: ZERO background wakeups
        // when cooldownDeadline == nil (idle or hidden), immune to NTP clock steps.
        .task(id: cooldownDeadline) {
            guard let deadline = cooldownDeadline else { return }
            while !Task.isCancelled {
                let rem = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(
                    deadline: deadline,
                    now: opdLockMonotonicNow()
                )
                cooldownSec = rem
                if rem <= 0 {
                    cooldownDeadline = nil
                    if bannerMessage.contains("秒后重试") {
                        bannerMessage = ""
                    }
                    break
                }
                bannerMessage = "请 \(rem) 秒后重试"
                try? await Task.sleep(for: .milliseconds(500))
            }
        }
    }

    @ViewBuilder
    private var unlockingCard: some View {
        let bubbleShape = OPDLockPopoverBubbleShape(cornerRadius: 26, arrowWidth: 36, arrowHeight: OPDLockPinPadView.popoverArrowHeight)
        let inner = VStack(spacing: 12) {
            Image(systemName: "lock.open.fill")
                .font(.system(size: 32, weight: .semibold))
                .foregroundStyle(.white)
            Text("正在解锁…")
                .font(.system(size: 14, weight: .medium, design: .rounded))
                .foregroundStyle(.white.opacity(0.9))
        }
        .padding(.bottom, OPDLockPinPadView.popoverArrowHeight)
        .frame(maxWidth: .infinity, maxHeight: .infinity)

        if embeddedInMorphShell {
            inner
        } else {
            GlassEffectContainer(spacing: 8) {
                inner
                    .glassEffect(.clear.tint(Color.black.opacity(0.28)), in: bubbleShape)
                    .overlay(bubbleShape.stroke(Color.white.opacity(0.28), lineWidth: 0.9))
            }
            .padding(OPDLockPinPadView.glassOuterMargin)
            .environment(\.colorScheme, .dark)
        }
    }

    // MARK: PIN mode

    @ViewBuilder
    private var pinContent: some View {
        OPDLockPinPadView(
            pinLength: autoSubmitLength ?? max(4, enteredPin.count),
            filledCount: enteredPin.count,
            isVerifying: isVerifying,
            bannerMessage: bannerMessage,
            isCooldown: cooldownSec > 0,
            embeddedInMorphShell: embeddedInMorphShell,
            fixedCardSize: fixedCardSize,
            contentRevealed: contentRevealed,
            reduceMotion: reduceMotion,
            onDigit: { handleDigit($0) },
            onDelete: { handleDelete() },
            onSwitchToPassword: { switchMode(.password) },
            onSwitchToPattern: (patternEnabled && !forceNative) ? { switchMode(.pattern) } : nil,
            onDismiss: onDismiss
        )
    }

    // MARK: Pattern mode

    @ViewBuilder
    private func patternInterior(innerW: CGFloat, innerH: CGFloat) -> some View {
        let arrowH = OPDLockPinPadView.popoverArrowHeight
        let bodyH = max(180, innerH - arrowH)
        let gridSz = min(innerW - 36, bodyH - 96, 220.0)
        VStack(spacing: 10) {
            HStack(spacing: 6) {
                if pinEnabled && !forceNative {
                    Button { switchMode(.pin) } label: {
                        Image(systemName: "circle.grid.3x3.fill")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.84))
                            .frame(width: 24, height: 24)
                            .background(Circle().fill(Color.white.opacity(0.14)))
                            .overlay(Circle().strokeBorder(Color.white.opacity(0.24), lineWidth: 0.7))
                    }
                    .buttonStyle(.plain)
                    .focusEffectDisabled()
                } else {
                    Color.clear.frame(width: 24, height: 24)
                }

                Spacer(minLength: 4)
                Text(!bannerMessage.isEmpty ? bannerMessage : (hidePattern ? "绘制手势（隐私）" : "绘制手势"))
                    .font(.system(size: 12, weight: .medium, design: .rounded))
                    .foregroundStyle(.white.opacity(0.9))
                    .lineLimit(1)
                Spacer(minLength: 4)

                Button(action: onDismiss) {
                    Image(systemName: "xmark")
                        .font(.system(size: 10.5, weight: .bold))
                        .foregroundStyle(.white.opacity(0.84))
                        .frame(width: 24, height: 24)
                        .background(Circle().fill(Color.white.opacity(0.14)))
                        .overlay(Circle().strokeBorder(Color.white.opacity(0.24), lineWidth: 0.7))
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()
            }

            if gridSz > 110 {
                OPDPatternGridView(
                    gridSize: gridSz,
                    hideTrail: hidePattern,
                    isDisabled: entryLocked,
                    isError: isErrorState
                ) { nodes in
                    submitPattern(nodes)
                }
            }

            Button { switchMode(.password) } label: {
                HStack(spacing: 5) {
                    Image(systemName: "keyboard")
                        .font(.system(size: 12, weight: .semibold))
                    Text("使用系统密码")
                        .font(.system(size: 12, weight: .medium, design: .rounded))
                }
                .foregroundStyle(.white.opacity(0.92))
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background(Capsule().fill(Color.white.opacity(0.16)))
                .overlay(Capsule().strokeBorder(Color.white.opacity(0.26), lineWidth: 0.75))
            }
            .buttonStyle(.plain)
            .focusEffectDisabled()
        }
        .padding(.horizontal, 16)
        .padding(.top, 14)
        .padding(.bottom, 20 + arrowH)
        .frame(width: innerW, height: innerH, alignment: .top)
    }

    @ViewBuilder
    private var patternContent: some View {
        if embeddedInMorphShell, let fixed = fixedCardSize {
            patternInterior(innerW: fixed.width, innerH: fixed.height)
        } else {
            let arrowH = OPDLockPinPadView.popoverArrowHeight
            let outerMargin: CGFloat = embeddedInMorphShell ? 0 : OPDLockPinPadView.glassOuterMargin
            let bubbleShape = OPDLockPopoverBubbleShape(cornerRadius: 26, arrowWidth: 36, arrowHeight: arrowH)
            GeometryReader { geo in
                let innerW = max(180, geo.size.width - outerMargin * 2)
                let innerH = max(200, geo.size.height - outerMargin * 2)
                let interior = patternInterior(innerW: innerW, innerH: innerH)

                if embeddedInMorphShell {
                    interior
                        .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
                } else {
                    GlassEffectContainer(spacing: 8) {
                        interior
                            .glassEffect(.clear.tint(Color.black.opacity(0.28)), in: bubbleShape)
                            .overlay(bubbleShape.stroke(Color.white.opacity(0.28), lineWidth: 0.9))
                    }
                    .padding(outerMargin)
                    .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
                    .environment(\.colorScheme, .dark)
                }
            }
        }
    }
}

// MARK: - Unified Liquid Glass Morph Stage (120 Hz pre-warmed PIN ↔ QWERTY morph)

@MainActor
final class OPDLockPopoverStageModel: ObservableObject {
    @Published var activeSurface: OPDLockUnlockSurfaceState = .pin
    @Published var isPresented: Bool = false
    @Published var contentRevealed: Bool = false
    @Published var unlockStatus: OPDLockUnlockStatus? = nil
    @Published var fallbackPinLength: Int = 6
    @Published var fallbackFilledCount: Int = 0
    @Published var resetToken: Int = 0
    @Published var lockoutGeneration: Int = 0
    @Published var lockoutFailCount: Int = 0
    @Published var lockoutCooldownRemaining: Int = 0
    @Published var lockoutDeadline: TimeInterval? = nil
    @Published var lockoutTriesUntilNextLock: Int = 0
    @Published var reduceMotion: Bool = false
    /// Prevents syncLockStageModel() from re-importing an already-expired initial
    /// cooldown from the immutable status snapshot on subsequent appearance syncs.
    var hasAppliedInitialLockout: Bool = false

    let pinCardSize: CGSize
    let qwertyCardSize: CGSize
    /// False in cold-boot root LoginWindow sessions: PIN/pattern UI is disabled
    /// and only the full QWERTY popover is mounted.
    let pinAllowed: Bool

    init(pinCardSize: CGSize, qwertyCardSize: CGSize, pinAllowed: Bool = true) {
        self.pinCardSize = pinCardSize
        self.qwertyCardSize = qwertyCardSize
        self.pinAllowed = pinAllowed
        self.activeSurface = pinAllowed ? .pin : .qwerty
    }

    var activeCardSize: CGSize {
        (!pinAllowed || activeSurface == .qwerty) ? qwertyCardSize : pinCardSize
    }

    var canSwitchToPin: Bool {
        guard pinAllowed else { return false }
        guard let status = unlockStatus else { return true }
        return !status.forceNativePassword && (status.pinEnabled || status.patternEnabled)
    }
}

struct OPDLockPopoverStageView: View {
    @ObservedObject var model: OPDLockPopoverStageModel
    let bottomBleed: CGFloat
    let onFallbackDigit: (String) -> Void
    let onFallbackDelete: () -> Void
    let onVerifyPin: (String, @escaping OPDLockVerifyDone) -> Void
    let onVerifyPattern: (String, @escaping OPDLockVerifyDone) -> Void
    let onHidKey: (_ mods: UInt8, _ usage: UInt8) -> Void
    let isHardwareCapsLockOn: () -> Bool
    let onSwitchSurface: (OPDLockUnlockSurfaceState) -> Void
    let onForceNativePassword: (_ markVaultCorrupt: Bool) -> Void
    let onDismiss: () -> Void

    var body: some View {
        let cardSize = model.activeCardSize
        let isQwerty = (!model.pinAllowed || model.activeSurface == .qwerty)
        let arrowH = OPDLockPinPadView.popoverArrowHeight
        let bubbleShape = OPDLockPopoverBubbleShape(cornerRadius: 26, arrowWidth: 36, arrowHeight: arrowH)
        let revealed = model.contentRevealed
        let reduce = model.reduceMotion

        // Single-pass Liquid Glass morph shell:
        // - Exactly ONE outer .glassEffect backdrop sampler on the popover bubble
        //   (zero nested keycap .glassEffect passes on PIN/QWERTY cards -> ~33×
        //   less compositor work; the pattern grid keeps its shared node view).
        // - Both PIN and QWERTY interiors stay pre-mounted at their fixed card
        //   sizes (zero GeometryReader, zero view teardown/rebuild on switch);
        //   in cold-boot root LoginWindow sessions (`pinAllowed == false`), only
        //   the compact full QWERTY popover is mounted.
        // - Hardware scissor .clipped() avoids per-frame custom path masks, and
        //   open/close droplet bloom runs on WindowServer's 120 Hz CA render server.
        GlassEffectContainer(spacing: 8) {
            ZStack(alignment: .bottom) {
                // Pre-mounted PIN / Pattern surface (omitted in root LoginWindow)
                if model.pinAllowed {
                    Group {
                        if let status = model.unlockStatus {
                            OPDLockUnlockPanel(
                                pinEnabled: status.pinEnabled,
                                patternEnabled: status.patternEnabled,
                                initialMode: OPDLockUnlockMode.initial(
                                    defaultMode: status.defaultMode,
                                    pinEnabled: status.pinEnabled,
                                    patternEnabled: status.patternEnabled,
                                    forceNative: status.forceNativePassword),
                                defaultMode: status.defaultMode,
                                initialForceNative: status.forceNativePassword,
                                hidePattern: status.hidePattern,
                                autoSubmitLength: status.pinEnabled ? status.pinLength : nil,
                                initialFailCount: max(status.failCount, model.lockoutFailCount),
                                initialCooldownRemaining: max(status.cooldownRemaining, model.lockoutCooldownRemaining),
                                initialTriesUntilNextLock: model.lockoutTriesUntilNextLock > 0 ? model.lockoutTriesUntilNextLock : status.triesUntilNextLock,
                                resetToken: model.resetToken,
                                lockoutGeneration: model.lockoutGeneration,
                                lockoutFailCount: model.lockoutFailCount,
                                lockoutCooldownRemaining: model.lockoutCooldownRemaining,
                                lockoutDeadline: model.lockoutDeadline,
                                lockoutTriesUntilNextLock: model.lockoutTriesUntilNextLock,
                                embeddedInMorphShell: true,
                                fixedCardSize: model.pinCardSize,
                                isPresented: model.isPresented,
                                contentRevealed: revealed,
                                reduceMotion: reduce,
                                onForceNativePassword: onForceNativePassword,
                                onVerifyPin: onVerifyPin,
                                onVerifyPattern: onVerifyPattern,
                                onSwitchToPassword: { onSwitchSurface(.qwerty) },
                                onDismiss: onDismiss
                            )
                        } else {
                            // Daemon status query is still in flight: keep digit keys
                            // disabled so raw PIN digits never inject into the native
                            // macOS password field before vault config lands.
                            OPDLockPinPadView(
                                pinLength: model.fallbackPinLength,
                                filledCount: 0,
                                isVerifying: !OPDLockStatusLoadingPolicy.isPinPadInteractive(hasUnlockStatus: false),
                                bannerMessage: "准备中…",
                                embeddedInMorphShell: true,
                                fixedCardSize: model.pinCardSize,
                                contentRevealed: revealed,
                                reduceMotion: reduce,
                                onDigit: onFallbackDigit,
                                onDelete: onFallbackDelete,
                                onSwitchToPassword: { onSwitchSurface(.qwerty) },
                                onDismiss: onDismiss
                            )
                        }
                    }
                    .frame(width: model.pinCardSize.width, height: model.pinCardSize.height, alignment: .bottom)
                    .scaleEffect(isQwerty ? 0.94 : 1.0, anchor: .bottom)
                    .opacity(isQwerty ? 0.0 : 1.0)
                    .allowsHitTesting(!isQwerty)
                    .accessibilityHidden(isQwerty)
                }

                // Pre-mounted compact 4-row QWERTY surface
                OPDLockQwertyPopoverView(
                    canSwitchToPin: model.canSwitchToPin,
                    embeddedInMorphShell: true,
                    fixedCardSize: model.qwertyCardSize,
                    isActive: isQwerty && model.isPresented,
                    contentRevealed: revealed,
                    reduceMotion: reduce,
                    isHardwareCapsLockOn: isHardwareCapsLockOn,
                    onHidKey: onHidKey,
                    onSwitchToPin: { onSwitchSurface(.pin) },
                    onDismiss: onDismiss
                )
                .frame(width: model.qwertyCardSize.width, height: model.qwertyCardSize.height, alignment: .bottom)
                .scaleEffect(isQwerty ? 1.0 : 0.94, anchor: .bottom)
                .opacity(isQwerty ? 1.0 : 0.0)
                .allowsHitTesting(isQwerty)
                .accessibilityHidden(!isQwerty)
            }
            .frame(width: cardSize.width, height: cardSize.height, alignment: .bottom)
            .clipped()
            .glassEffect(.clear.tint(Color.black.opacity(0.28)), in: bubbleShape)
            .overlay(
                bubbleShape
                    .stroke(Color.white.opacity(0.28), lineWidth: 0.9)
            )
            .animation(
                reduce ? .none : .spring(response: 0.34, dampingFraction: 0.78, blendDuration: 0.06),
                value: model.activeSurface
            )
        }
        .padding(.bottom, bottomBleed)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
        .environment(\.colorScheme, .dark)
    }
}
